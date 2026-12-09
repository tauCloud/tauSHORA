#include <tau/shora/array/stripe_array.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

#include <sys/random.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

using namespace tau::shora;

namespace
{
thread_local bool fixture_entropy = false;
thread_local std::uint64_t entropy_state = 0;

struct fixture
{
    std::vector<std::shared_ptr<media_image>> metadata;
    std::vector<std::shared_ptr<zoned_media_image>> data;
    std::vector<std::shared_ptr<storage_device>> md;
    std::vector<std::shared_ptr<zoned_device>> zd;
    std::shared_ptr<simulation_scheduler> scheduler;
    byte_buffer checkpoint;

    void connect()
    {
        scheduler = std::make_shared<simulation_scheduler>();
        md.clear();
        zd.clear();
        for (const auto& m : metadata)
        {
            md.push_back(std::make_shared<memory_device>(m, scheduler));
        }
        for (const auto& d : data)
        {
            zd.push_back(std::make_shared<memory_zoned_device>(d, scheduler));
        }
    }

    void member(const std::string& id)
    {
        // Tails, the checksum arena, a 1 MiB journal region (format v8) and the user arena.
        metadata.push_back(std::make_shared<media_image>(id, checkpoint_store::media_size + 3_MiB));
        data.push_back(std::make_shared<zoned_media_image>(id, physical_geometry{512, 128, 120, 0, 0}, 4));
    }

    fixture(raid_config config, unsigned format, unsigned job)
    {
        for (unsigned i = 0; i < config.members; ++i)
        {
            member("member-" + std::to_string(i));
        }
        connect();
        {
            // A small explicit journal keeps the fixtures cheap to clone. Format 1 on RAID5 also sets
            // the rotate feature bit.
            array_options options;
            options.journal_bytes = 1_MiB;
            options.group_max_bytes = 256_KiB;
            const bool rotate = format && config.layout == raid_layout::raid5;
            stripe_array array(checkpoint_store::create(md, config, "fuzz-native"), zd, 3, 4096, rotate, options);
            array.create_volume("v", 2);
            array.append_volume("v", 0, byte_buffer(3 * 4096 + 512, 37));
            array.manage_volume("v", 0, zone_op::close);
            array.append_volume("v", 1, byte_buffer(512, 41));
            if (format)
            {
                auto lease = array.acquire_volume("v");
                array.create_index("v", "user", 16, 16, lease);
                paged_index::index_payload value{};
                value[0] = 43;
                std::array<paged_index::index_change, 1> changes{{{3, value}}};
                array.index_apply("v", "user", changes, byte_buffer{47}, lease);
            }
            if (job == 1)
            {
                array.begin_maintenance(stripe_maintenance_kind::rebalance);
                array.pause_maintenance(true);
            }
            else if (job == 2)
            {
                member("replacement");
                auto m = std::make_shared<memory_device>(metadata.back(), scheduler);
                auto d = std::make_shared<memory_zoned_device>(data.back(), scheduler);
                array.begin_replacement({{0, {m, d}}});
                unsigned steps = 0;
                while (!array.writable())
                {
                    array.step_rebuild(4096);
                    require(++steps < 10000, errc::resource, "fuzz fixture enrollment did not finish");
                }
                require(array.rebuild_status().has_value(), errc::corrupt, "fuzz fixture lost active rebuild");
                array.pause_rebuild(true);
            }
        }
        connect();
        checkpoint = checkpoint_store::assemble(md, false).payload();
        // Every generated fixture must reach the public assembly and inspection
        // path before it is used as a mutation seed.
        stripe_array reopened(checkpoint_store::assemble(md, false), zd);
        require(
            reopened.report_zones().size() == 3 && reopened.volume_ids() == std::vector<std::string>{"v"},
            errc::corrupt,
            "invalid fuzz fixture"
        );
    }

    fixture(const fixture& other)
        : checkpoint(other.checkpoint)
    {
        for (const auto& m : other.metadata)
        {
            metadata.push_back(std::make_shared<media_image>(*m));
        }
        for (const auto& d : other.data)
        {
            data.push_back(std::make_shared<zoned_media_image>(*d));
        }
        connect();
    }
};

const std::vector<fixture>& fixtures()
{
    static const auto values = []
    {
        std::vector<fixture> result;
        result.reserve(18);
        for (auto config :
             {raid_config{raid_layout::mirror, 2},
              raid_config{raid_layout::raid5, 3},
              raid_config{raid_layout::raid6, 4}})
        {
            for (unsigned format = 0; format < 2; ++format)
            {
                for (unsigned job = 0; job < 3; ++job)
                {
                    result.emplace_back(config, format, job);
                }
            }
        }
        return result;
    }();
    return values;
}

std::size_t offset(std::span<const std::uint8_t> input)
{
    return std::size_t(input[0]) | (std::size_t(input[1]) << 8);
}

byte_buffer mutate(const byte_buffer& base, std::span<const std::uint8_t> input)
{
    byte_buffer result = base;
    if (input.empty())
    {
        return result;
    }
    const auto mode = input[0] % 5;
    input = input.subspan(1);
    if (mode == 0)
    {
        // Offset/XOR programs preserve process-local index incarnation UUIDs.
        while (input.size() >= 3)
        {
            auto at = offset(input);
            if (at < result.size())
            {
                result[at] ^= input[2];
            }
            input = input.subspan(3);
        }
    }
    else if (mode == 1 && input.size() >= 2)
    {
        auto at = offset(input);
        input = input.subspan(2);
        if (at < result.size())
        {
            std::copy_n(input.begin(), std::min(input.size(), result.size() - at), result.begin() + at);
        }
    }
    else if (mode == 2 && input.size() >= 2)
    {
        result.resize(std::min(offset(input), result.size()));
    }
    else if (mode == 3)
    {
        auto size = std::min(input.size(), checkpoint_store::max_payload - result.size());
        result.insert(result.end(), input.begin(), input.begin() + size);
    }
    else if (mode == 4)
    {
        result.assign(input.begin(), input.end());
    }
    return result;
}
} // namespace

// Only this fuzz executable wraps getrandom, and only fixture construction
// uses deterministic bytes. Production targets retain the actual OS entropy.
extern "C" ssize_t __real_getrandom(void*, std::size_t, unsigned);

extern "C" ssize_t __wrap_getrandom(void* buffer, std::size_t size, unsigned flags)
{
    if (!fixture_entropy)
    {
        return __real_getrandom(buffer, size, flags);
    }
    auto* bytes = static_cast<std::uint8_t*>(buffer);
    for (std::size_t i = 0; i < size; ++i)
    {
        auto value = (entropy_state += 0x9e3779b97f4a7c15ULL);
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        bytes[i] = static_cast<std::uint8_t>(value ^ (value >> 31));
    }
    return static_cast<ssize_t>(size);
}

extern "C" int LLVMFuzzerInitialize(int* argc, char*** argv)
{
#ifdef __GLIBC__
    // Every input clones a fixture's metadata and data images. Keep those blocks on the heap rather
    // than mapping and unmapping them per run, which costs kernel page faults.
    mallopt(M_MMAP_THRESHOLD, 32 << 20);
    mallopt(M_TRIM_THRESHOLD, 1 << 30);
#endif
    fixture_entropy = true;
    entropy_state = 0;
    const auto& seeds = fixtures();
    fixture_entropy = false;
    for (int i = 1; i < *argc; ++i)
    {
        std::string_view argument = (*argv)[i];
        constexpr std::string_view prefix = "--write-seeds=";
        if (!argument.starts_with(prefix))
        {
            continue;
        }
        std::filesystem::path path(argument.substr(prefix.size()));
        require(!path.empty() && !std::filesystem::exists(path), errc::invalid, "seed directory must be new");
        std::filesystem::create_directories(path);
        for (std::size_t n = 0; n < seeds.size(); ++n)
        {
            std::ofstream output(path / ("fixture-" + std::to_string(n)), std::ios::binary);
            std::array<char, 2> bytes{static_cast<char>(n), 0};
            output.write(bytes.data(), bytes.size());
            require(bool(output), errc::io, "cannot write fuzz seed");
            std::cout << "fixture " << n << " checkpoint_bytes=" << seeds[n].checkpoint.size()
                      << " crc32c=" << crc32c(seeds[n].checkpoint) << '\n';
        }
        std::cout << "Wrote " << seeds.size() << " native v8, mirror/RAID5/RAID6, idle/maintenance/rebuild seeds\n";
        std::exit(0);
    }
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (!size || size > checkpoint_store::max_payload)
    {
        return 0;
    }
    const auto& seeds = fixtures();
    fixture copy(seeds[data[0] % seeds.size()]);
    auto checkpoint = mutate(copy.checkpoint, std::span(data + 1, size - 1));
    try
    {
        {
            auto store = checkpoint_store::assemble(copy.md);
            store.commit(checkpoint);
        }
        // Store CRCs and certificates are valid, so coverage reaches the native
        // parser rather than stopping at the outer integrity envelope.
        stripe_array array(checkpoint_store::assemble(copy.md, false), copy.zd);
        const auto zones = array.report_zones();
        for (std::size_t i = 0; i < std::min<std::size_t>(zones.size(), 4); ++i)
        {
            (void)array.read(zones[i].start, 1);
        }
        for (const auto& name : array.volume_ids())
        {
            (void)array.report_volume(name);
        }
        if (array.has_index("user"))
        {
            (void)array.index_get("user", 3);
        }
        if (!array.rebuild_status())
        {
            array.scrub();
        }
    }
    catch (const error&)
    {
        // Malformed or physically inconsistent checkpoints must fail closed.
        // Other exceptions, sanitizer findings, hangs and allocation failures
        // are findings; never convert those to successful input rejection.
    }
    return 0;
}
