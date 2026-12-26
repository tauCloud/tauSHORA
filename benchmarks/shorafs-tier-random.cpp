#include <tau/shora/cache/file_cache.hpp>
#include <tau/shora/cache/record_cache.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <iostream>
#include <numeric>
#include <random>
#include <string_view>

namespace
{
using namespace tau::shora;
constexpr auto page = file_cache::page_size;
constexpr auto slot = record_cache::slot_size;
constexpr auto header = record_cache::header_size;
constexpr auto file_bytes = 32_GiB, ram_bytes = 16_MiB, tier_bytes = 6_GiB;
constexpr auto address_count = file_bytes / page;
constexpr auto slot_count = (tier_bytes - header) / slot;
constexpr unsigned seed = 2026;
static_assert(slot == 2 * page && header == 2 * page && address_count <= UINT32_MAX);

// A private in-memory adapter for this workload only. The record key and
// byte address each have zero tails. Verify this property before compressing
// either page, so a format change cannot silently truncate a record.
class tier_image final : public storage_device
{
    struct record
    {
        std::array<std::uint8_t, 160> key{};
        std::array<std::uint8_t, 8> payload{};
    };

    const std::string id_ = "synthetic";
    std::array<byte_buffer, 2> labels_;
    std::vector<record> records_;
    std::uint64_t writes_ = 0, bytes_ = 0;

    static void save(std::span<std::uint8_t> out, std::span<const std::uint8_t> in)
    {
        require(
            in.size() == page && std::ranges::all_of(in.subspan(out.size()), [](auto b) { return b == 0; }),
            errc::invalid,
            "unexpected nonzero record suffix"
        );
        std::ranges::copy(in.first(out.size()), out.begin());
    }

public:
    const std::string& identity() const override
    {
        return id_;
    }

    std::uint64_t size() const override
    {
        return tier_bytes;
    }

    void flush() override
    {
    }

    byte_buffer read(std::uint64_t at, std::size_t count) const override
    {
        require(at <= size() && count <= size() - at, errc::bounds, "tier read outside image");
        if (labels_[0].empty())
        {
            return byte_buffer(count); // create_empty's initial zero scan
        }
        if (at < header)
        {
            require(at % page == 0 && count == page, errc::bounds, "invalid label read");
            return labels_.at(at / page);
        }
        require(at % slot == 0 && count == slot, errc::bounds, "invalid tier read");
        byte_buffer bytes(slot);
        if (!records_.empty())
        {
            const auto& saved = records_.at((at - header) / slot);
            std::ranges::copy(saved.key, bytes.begin());
            std::ranges::copy(saved.payload, bytes.begin() + page);
        }
        return bytes;
    }

    void write(std::uint64_t at, std::span<const std::uint8_t> data) override
    {
        require(at % page == 0 && at <= size() && data.size() <= size() - at, errc::bounds, "invalid tier write");
        if (at < header)
        {
            require(data.size() == page, errc::bounds, "invalid label write");
            labels_.at(at / page).assign(data.begin(), data.end());
            return;
        }
        require(data.size() == page || (at % slot == 0 && data.size() == slot), errc::bounds, "invalid record write");
        if (records_.empty())
        {
            records_.resize(slot_count);
        }
        auto& saved = records_.at((at - header) / slot);
        ++writes_;
        bytes_ += data.size();
        if (at % slot == 0)
        {
            save(saved.key, data.first(page));
            data = data.subspan(page);
        }
        if (!data.empty())
        {
            save(saved.payload, data);
        }
    }

    std::uint64_t writes() const
    {
        return writes_;
    }

    std::uint64_t bytes() const
    {
        return bytes_;
    }
};

void encode_address(std::span<std::uint8_t> data, std::uint64_t address)
{
    for (unsigned i = 0; i < 8; ++i)
    {
        data[i] = static_cast<std::uint8_t>(address >> (8 * i));
    }
}

struct workload
{
    std::shared_ptr<tier_image> image = std::make_shared<tier_image>();
    std::shared_ptr<record_cache> tier = record_cache::create_empty(image, slot_count);
    file_cache cache{ram_bytes, true, tier};
    std::uint64_t reads = 0;

    byte_buffer load(std::uint64_t offset, std::size_t count)
    {
        require(
            count == page && offset % page == 0 && offset <= file_bytes - page,
            errc::bounds,
            "invalid source read"
        );
        ++reads;
        byte_buffer data(page);
        encode_address(data, offset);
        return data;
    }

    void run(std::span<const std::uint32_t> trace, std::string_view pass)
    {
        // The synchronous reader is scoped to this pass. The policy and its
        // volatile proofs live for all three passes on the same image.
        const file_cache::file
            source{41, 8, file_bytes, [this](auto at, auto count) { return load(at, count); }, {}, true};
        const auto ram = cache.stats();
        const auto media = tier->stats();
        const auto original_reads = reads;
        const auto calls = image->writes();
        const auto bytes = image->bytes();

        std::array<std::uint8_t, page> expected{};
        std::uint32_t trace_crc = 0;
        for (auto number : trace)
        {
            const auto offset = std::uint64_t{number} * page;
            encode_address(expected, offset);
            trace_crc = extend_crc32c(trace_crc, std::span(expected).first(8));
            const auto data = cache.read(source, offset, page);
            require(std::ranges::equal(data, expected), errc::corrupt, "incorrect page returned");
        }

        const auto after = tier->stats();
        const auto hits = cache.stats().hits - ram.hits;
        require(after.enabled && !after.errors && !after.corrupt, errc::io, "tier failed during benchmark");
        require(
            hits + (after.hits - media.hits) + (reads - original_reads) == trace.size(),
            errc::invalid,
            "cache service counts do not add up"
        );
        std::cout << seed << ',' << file_bytes << ',' << ram_bytes << ',' << tier_bytes << ',' << after.slots << ','
                  << trace.size() << ',' << (media.random_fills ? "random" : "default") << ',' << pass << ','
                  << trace_crc << ',' << hits << ',' << after.hits - media.hits << ',' << after.misses - media.misses
                  << ',' << reads - original_reads << ',' << after.writes - media.writes << ','
                  << image->writes() - calls << ',' << image->bytes() - bytes << '\n'
                  << std::flush;
    }
};

void compare(std::size_t count)
{
    for (const bool random : {false, true})
    {
        std::mt19937 engine(seed); // NOLINT(bugprone-random-generator-seed) Replayable workload.
        std::vector<std::uint32_t> order(address_count);
        std::iota(order.begin(), order.end(), 0U);
        std::shuffle(order.begin(), order.end(), engine);
        workload experiment;
        if (random)
        {
            experiment.tier->enable_random_fills();
        }
        const auto trace = std::span(order).first(count);
        experiment.run(trace, "cold");
        experiment.run(trace, "replay");
        std::shuffle(order.begin(), order.end(), engine);
        experiment.run(trace, "reshuffled");
    }
}

std::size_t requests(std::string_view text)
{
    std::size_t count = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
    require(
        parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && count && count <= address_count,
        errc::invalid,
        "page count must be between 1 and 8388608"
    );
    return count;
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        tau::shora::require(argc <= 2, tau::shora::errc::invalid, "usage: shora_fs_tier_random [pages]");
        const auto count = argc == 2 ? requests(argv[1]) : 0;
        std::cout << "seed,file_bytes,ram_bytes,tier_bytes,slots,requests,policy,pass,trace_crc32c,ram_hits,"
                     "tier_hits,tier_misses,backing_reads,tier_fills,write_calls,write_bytes\n";
        if (count)
        {
            compare(count);
        }
        else
        {
            compare(32768);
            compare(262144);
            compare(address_count);
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
