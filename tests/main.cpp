#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/control/control.hpp>
#include <tau/shora/device/discovery.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/device/zoned_device.hpp>
#include <tau/shora/frontend/dispatch.hpp>
#include <tau/shora/meta/paged_index.hpp>
#include <tau/shora/pool/pool.hpp>
#include "../apps/lab/native_write_buffer.hpp"
#include "../apps/lab/pool_zone_budget.hpp"
#include "../apps/lab/ublk_pending.hpp"
#include "../apps/lab/ublk_read_workers.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <set>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace tau::shora;

namespace
{
std::size_t checks = 0;

void check(bool b, const char* message)
{
    ++checks;
    if (!b)
    {
        throw std::runtime_error(message);
    }
}

template <class F>
void rejects(F&& f)
{
    bool rejected = false;
    try
    {
        f();
    }
    catch (const error&)
    {
        rejected = true;
    }
    check(rejected, "operation should have failed");
}

struct test_rig
{
    raid_config config;
    std::vector<std::shared_ptr<media_image>> media;
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::vector<std::shared_ptr<storage_device>> devices;

    explicit test_rig(raid_config c, std::size_t bytes = checkpoint_store::media_size)
        : config(c)
    {
        for (std::uint32_t i = 0; i < c.members; ++i)
        {
            media.push_back(std::make_shared<media_image>("disk-" + std::to_string(i), bytes));
        }
        restart();
    }

    test_rig(const test_rig& other)
        : config(other.config)
    {
        for (const auto& m : other.media)
        {
            media.push_back(std::make_shared<media_image>(*m));
        }
        restart();
    }

    void restart(const std::set<std::uint32_t>& missing = {})
    {
        devices.clear();
        scheduler = std::make_shared<simulation_scheduler>();
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            if (!missing.contains(i))
            {
                devices.push_back(std::make_shared<memory_device>(media[i], scheduler));
            }
        }
    }

    checkpoint_store create()
    {
        return checkpoint_store::create(devices, config, "test-pool");
    }
};

const std::vector<raid_config> layouts{{raid_layout::mirror, 2}, {raid_layout::raid5, 3}, {raid_layout::raid6, 4}};

void base_tests()
{
    byte_buffer vector{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    check(crc32c(vector) == 0xe3069283, "CRC32C known vector");
    byte_buffer unaligned(160);
    std::mt19937 crc_input(77);
    for (auto& byte : unaligned)
    {
        byte = static_cast<std::uint8_t>(crc_input());
    }
    for (unsigned offset = 0; offset < 8; ++offset)
    {
        for (unsigned size = 0; size <= 143; ++size)
        {
            auto input = std::span(unaligned).subspan(offset, size);
            std::uint32_t crc = UINT32_MAX;
            for (auto byte : input)
            {
                crc ^= byte;
                for (unsigned bit = 0; bit < 8; ++bit)
                {
                    crc = (crc >> 1) ^ ((crc & 1U) ? 0x82f63b78U : 0U);
                }
            }
            check(crc32c(input) == ~crc, "CRC32C preserves the on-disk checksum across unaligned word boundaries");
        }
    }
    auto record = frame(vector);
    check(unframe(record) == vector, "frame round trip");
    for (std::size_t i = 0; i < record.size(); ++i)
    {
        auto bad = record;
        bad[i] ^= 0x40;
        rejects([&] { unframe(bad); });
        rejects([&] { unframe(std::span(record).first(i)); });
    }
    rejects([] { checked_add(UINT64_MAX, 1); });
    rejects([] { checked_mul(UINT64_MAX, 2); });
    check(json_quote("\"\\\n") == "\"\\\"\\\\\\u000a\"", "JSON escaping");
}

void device_tests()
{
    auto m = std::make_shared<media_image>("m", 128);
    auto s = std::make_shared<simulation_scheduler>();
    memory_device dev(m, s);
    dev.write(0, byte_buffer(8, 1));
    dev.write(8, byte_buffer(8, 2));
    dev.persist_pending(1);
    dev.power_cut();
    check(dev.read(0, 8) == byte_buffer(8), "unflushed write loss");
    check(dev.read(8, 8) == byte_buffer(8, 2), "out of order persistence");
    dev.write(0, byte_buffer(8, 3));
    dev.persist_pending(0, 3);
    dev.power_cut();
    check(dev.read(0, 8) == byte_buffer({3, 3, 3, 0, 0, 0, 0, 0}), "torn persistence");
    dev.write(0, byte_buffer(8, 4));
    dev.flush();
    dev.power_cut();
    check(dev.read(0, 8) == byte_buffer(8, 4), "flush durability");
    rejects([&] { dev.write(127, byte_buffer(2)); });
    auto path = std::filesystem::temp_directory_path() / ("taushora-test-" + std::to_string(getpid()) + ".snapshot");
    save_media(*m, path);
    auto loaded = load_media(path);
    check(loaded->bytes == m->bytes && loaded->identity == "m", "file restart image");
    std::filesystem::remove(path);
}

void physical_zone_tests()
{
    for (auto sector : {512U, 4096U})
    {
        physical_geometry g{sector, 8, 6, 1, 2};
        auto media = std::make_shared<zoned_media_image>("physical", g, 3);
        auto scheduler = std::make_shared<simulation_scheduler>();
        memory_zoned_device device(media, scheduler);
        device.write(0, byte_buffer(sector, 13));
        device.power_cut();
        check(
            device.report_zones()[0].wp == sector && device.read(0, sector) == byte_buffer(sector),
            "physical pointer can lead durable data"
        );
        rejects([&] { device.write(0, byte_buffer(sector)); });
        device.write(sector, byte_buffer(sector, 17));
        device.flush();
        rejects([&] { device.manage_zone(1, zone_op::open); });
        device.manage_zone(0, zone_op::close);
        device.write(8 * sector, byte_buffer(sector, 23));
        device.manage_zone(1, zone_op::close);
        rejects([&] { device.manage_zone(2, zone_op::open); });
        device.manage_zone(0, zone_op::finish);
        check(device.report_zones()[0].wp == 6 * sector, "physical finish reaches capacity");
        rejects([&] { device.write(6 * sector, byte_buffer(sector)); });
        device.manage_zone(2, zone_op::open);
        device.manage_zone(2, zone_op::close);
        device.manage_zone(0, zone_op::reset);
        check(
            device.report_zones()[0].wp == 0 && device.read(sector, sector) == byte_buffer(sector, 17),
            "reset retires pointer without erasing stale physical bytes"
        );
        device.write(0, byte_buffer(sector, 29));
        device.flush();
        check(
            device.read(0, sector) == byte_buffer(sector, 29) && device.read(sector, sector) == byte_buffer(sector, 17),
            "new generation cannot rely on raw-device zeroing"
        );
        rejects([&] { device.write(sector + 1, byte_buffer(sector)); });
        rejects([&] { device.write(sector, byte_buffer(6 * sector)); });
        rejects([&] { device.manage_zone(3, zone_op::reset); });

        bool observed_pointer_ahead = false;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t event = 0; event <= 3; ++event)
            {
                auto image = std::make_shared<zoned_media_image>("cut", g, 1);
                auto schedule = std::make_shared<simulation_scheduler>();
                bool ack = false;
                {
                    memory_zoned_device cut(image, schedule);
                    schedule->plan = fault_plan{event, fault, sector};
                    try
                    {
                        cut.write(0, byte_buffer(2 * sector, 31));
                        cut.flush();
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected physical I/O error");
                    }
                }
                memory_zoned_device restarted(image, std::make_shared<simulation_scheduler>());
                auto wp = restarted.report_zones()[0].wp;
                auto bytes = restarted.read(0, 2 * sector);
                check(wp <= 2 * sector && wp % sector == 0, "physical crash pointer remains sector-aligned");
                if (ack)
                {
                    check(
                        wp == 2 * sector && bytes == byte_buffer(2 * sector, 31),
                        "acknowledged physical flush persists data"
                    );
                }
                observed_pointer_ahead |= wp && bytes != byte_buffer(2 * sector, 31);
            }
        }
        check(observed_pointer_ahead, "fault suite exercises write-pointer/data divergence");
        auto reorder_image = std::make_shared<zoned_media_image>("reorder", g, 1);
        memory_zoned_device reorder(reorder_image, std::make_shared<simulation_scheduler>());
        reorder.write(0, byte_buffer(sector, 41));
        reorder.write(sector, byte_buffer(sector, 43));
        reorder.persist_pending(1);
        reorder.power_cut();
        check(
            reorder.report_zones()[0].wp == 2 * sector && reorder.read(0, sector) == byte_buffer(sector)
                && reorder.read(sector, sector) == byte_buffer(sector, 43),
            "physical cached writes can persist out of order"
        );
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t event = 0; event <= 2; ++event)
            {
                auto image = std::make_shared<zoned_media_image>(*reorder_image);
                auto schedule = std::make_shared<simulation_scheduler>();
                bool ack = false;
                memory_zoned_device reset(image, schedule);
                schedule->plan = fault_plan{event, fault, sector};
                try
                {
                    reset.manage_zone(0, zone_op::reset);
                    ack = true;
                }
                catch (const power_cut_event&)
                {
                }
                catch (const error& e)
                {
                    check(e.code == errc::io, "expected reset I/O error");
                }
                memory_zoned_device restarted(image, std::make_shared<simulation_scheduler>());
                auto wp = restarted.report_zones()[0].wp;
                check(wp == 0 || wp == 2 * sector, "interrupted physical reset retains old or new pointer");
                if (ack)
                {
                    check(wp == 0, "acknowledged physical reset survives reopen");
                }
                check(
                    restarted.read(sector, sector) == byte_buffer(sector, 43),
                    "physical reset does not promise data erasure"
                );
            }
        }
    }
}

struct temp_directory
{
    std::filesystem::path path;

    temp_directory()
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "taushora-XXXXXX").string();
        auto result = ::mkdtemp(pattern.data());
        if (!result)
        {
            throw std::runtime_error("mkdtemp failed");
        }
        path = result;
    }

    ~temp_directory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

void linux_guard_tests()
{
    temp_directory dir;
    auto path = (dir.path / "regular").string();
    auto file = file_device::create(path, checkpoint_store::media_size);
    file->write(0, byte_buffer(4096, 119));
    file->flush();
    file.reset();
    for (const auto& candidate : {path, (dir.path / "alias").string()})
    {
        if (candidate != path)
        {
            std::filesystem::create_symlink(path, candidate);
        }
        rejects([&] { linux_zoned_device::create_empty(candidate); });
        rejects([&] { linux_zoned_device::open(candidate, true); });
        rejects([&] { linux_zoned_device::open(candidate); });
    }
    file = file_device::open(path);
    check(file->read(0, 4096) == byte_buffer(4096, 119), "Linux adapter refuses regular files without modifying data");
}

void file_device_tests()
{
    temp_directory dir;
    auto path = (dir.path / "first").string();
    std::string identity;
    {
        auto file = file_device::create(path, checkpoint_store::media_size);
        identity = file->identity();
        file->write(15, byte_buffer(20, 7));
        file->flush();
        rejects([&] { file_device::create(path, checkpoint_store::media_size); });
        rejects([&] { file_device::open(path, true); });
        rejects([&] { file_device::open(path); });
        rejects([&] { file->write(UINT64_MAX, byte_buffer(1)); });
        auto child = ::fork();
        check(child >= 0, "fork");
        if (child == 0)
        {
            bool inherited_blocked = false, second_open_blocked = false;
            try
            {
                file->write(0, byte_buffer(1));
            }
            catch (const error&)
            {
                inherited_blocked = true;
            }
            try
            {
                file_device::open(path, true);
            }
            catch (const error&)
            {
                second_open_blocked = true;
            }
            ::_exit(inherited_blocked && second_open_blocked ? 0 : 1);
        }
        int status = 0;
        check(
            ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "cross-process writer fencing"
        );
    }
    auto renamed = (dir.path / "renamed").string();
    std::filesystem::rename(path, renamed);
    {
        auto file = file_device::open(renamed);
        auto second_reader = file_device::open(renamed);
        check(
            file->identity() == identity && file->read(15, 20) == byte_buffer(20, 7),
            "persistent identity/data after rename"
        );
        rejects([&] { file->write(0, byte_buffer(1)); });
        rejects([&] { file->flush(); });
        check(second_reader->identity() == identity, "shared read-only opens");
    }
    auto link = dir.path / "link";
    std::filesystem::create_symlink(renamed, link);
    rejects([&] { file_device::open(link); });
    std::filesystem::remove(link);
    std::filesystem::create_hard_link(renamed, link);
    rejects([&] { file_device::open(renamed); });
    std::filesystem::remove(link);
    {
        int fd = ::open(renamed.c_str(), O_RDWR | O_CLOEXEC);
        check(fd >= 0, "open bootstrap corruption fixture");
        std::uint8_t bad = 0;
        check(::pwrite(fd, &bad, 1, 0) == 1, "damage first bootstrap");
        ::close(fd);
        auto file = file_device::open(renamed);
        check(file->identity() == identity, "independent bootstrap fallback");
    }
    std::vector<std::string> paths{(dir.path / "a").string(), (dir.path / "b").string()};
    {
        std::vector<std::shared_ptr<storage_device>> files;
        for (auto& p : paths)
        {
            files.push_back(file_device::create(p, checkpoint_store::media_size));
        }
        auto store = checkpoint_store::create(files, {raid_layout::mirror, 2}, "persistent");
        store.commit(byte_buffer(4096, 11));
        auto observer = checkpoint_store::assemble(files);
        check(observer.healthy() && !observer.writable(), "same-adapter second writer refused");
        rejects([&] { observer.commit(byte_buffer(1)); });
        store.scrub();
    }
    auto child = ::fork();
    check(child >= 0, "fork restart fixture");
    if (child == 0)
    {
        try
        {
            std::vector<std::shared_ptr<storage_device>> files;
            for (auto& p : paths)
            {
                files.push_back(file_device::open(p, true));
            }
            auto store = checkpoint_store::assemble(files);
            store.commit(byte_buffer(4096, 19));
            ::_exit(0); // No destructor/clean engine shutdown is required.
        }
        catch (...)
        {
            ::_exit(1);
        }
    }
    int status = 0;
    check(
        ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "child durable commit"
    );
    std::vector<std::shared_ptr<storage_device>> files;
    for (auto it = paths.rbegin(); it != paths.rend(); ++it)
    {
        files.push_back(file_device::open(*it));
    }
    auto recovered = checkpoint_store::assemble(files, false);
    check(
        recovered.payload() == byte_buffer(4096, 19) && recovered.healthy() && !recovered.writable(),
        "process restart and reordered HDD-only assembly"
    );
}

void file_zoned_tests()
{
    temp_directory dir;
    auto path = (dir.path / "zoned").string();
    physical_geometry g{512, 32, 28, 2, 4};
    std::string identity;
    {
        auto file = file_zoned_device::create(path, g, 4, 1024 * 1024);
        identity = file->identity();
        file->write(0, byte_buffer(1024, 121));
        file->flush();
        file->metadata()->write(0, byte_buffer(512, 123));
        file->metadata()->flush();
        rejects([&] { file_zoned_device::open(path, true); });
        rejects([&] { file->write(0, byte_buffer(512)); });
    }
    {
        auto file = file_zoned_device::open(path, true);
        check(
            file->identity() == identity && file->report_zones()[0].wp == 1024
                && file->read(0, 1024) == byte_buffer(1024, 121),
            "persistent physical pointer and bytes reopen"
        );
        check(
            file->metadata()->read(0, 512) == byte_buffer(512, 123),
            "conventional metadata slice persists independently"
        );
        file->manage_zone(0, zone_op::reset);
        check(file->read(0, 1024) == byte_buffer(1024, 121), "persistent reset leaves physical stale bytes");
    }
    {
        auto file = file_zoned_device::open(path);
        check(file->report_zones()[0].wp == 0, "persistent reset pointer survives reopen");
        rejects([&] { file->write(0, byte_buffer(512)); });
        rejects([&] { file->manage_zone(0, zone_op::open); });
    }
    auto child = ::fork();
    check(child >= 0, "fork persistent native adapter");
    if (child == 0)
    {
        try
        {
            auto file = file_zoned_device::open(path, true);
            file->write(0, byte_buffer(512, 127));
            file->flush();
            ::_exit(0);
        }
        catch (...)
        {
            ::_exit(1);
        }
    }
    int status = 0;
    check(
        ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "persistent native child commit"
    );
    {
        auto file = file_zoned_device::open(path);
        check(
            file->read(0, 512) == byte_buffer(512, 127) && file->report_zones()[0].wp == 512,
            "persistent native adapter needs no clean shutdown"
        );
    }
    auto corrupt = [&](std::uint64_t offset)
    {
        auto fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        check(fd >= 0, "open zoned corruption fixture");
        std::uint8_t bad = 0;
        check(::pwrite(fd, &bad, 1, static_cast<off_t>(offset)) == 1, "damage zoned record");
        ::close(fd);
    };
    corrupt(file_device::data_offset);
    {
        auto file = file_zoned_device::open(path);
        check(file->identity() == identity, "independent zoned label fallback");
    }
    auto pointer_offset = file_device::data_offset + 8192 + 1024 * 1024;
    corrupt(pointer_offset + 4096); // Version 5; older version 4 describes reset.
    {
        auto file = file_zoned_device::open(path);
        check(
            file->report_zones()[0].wp == 0 && file->read(0, 512) == byte_buffer(512, 127),
            "torn pointer fallback does not erase physical data"
        );
    }
    corrupt(pointer_offset);
    rejects([&] { file_zoned_device::open(path); });
}

void raid_tests()
{
    std::mt19937 rng(1537);
    for (raid_config config : {raid_config{raid_layout::stripe, 1}, {raid_layout::stripe, 4}, {raid_layout::raid10, 4}})
    {
        byte_buffer bytes(1027);
        for (auto& byte : bytes)
        {
            byte = static_cast<std::uint8_t>(rng());
        }
        auto encoded = encode_shards(config, bytes);
        for (unsigned mask = 0; mask < (1U << config.members); ++mask)
        {
            std::vector<std::optional<byte_buffer>> shards(encoded.begin(), encoded.end());
            for (unsigned i = 0; i < config.members; ++i)
            {
                if (mask & (1U << i))
                {
                    shards[i].reset();
                }
            }
            const bool sufficient = config.layout == raid_layout::raid10 ? (mask & (mask >> 2)) == 0 : mask == 0;
            if (sufficient)
            {
                check(decode_shards(config, shards, bytes.size()) == bytes, "stripe or mirror-pair reconstruction");
            }
            else
            {
                rejects([&] { decode_shards(config, shards, bytes.size()); });
            }
        }
        if (config.layout == raid_layout::raid10)
        {
            std::vector<std::optional<byte_buffer>> shards(encoded.begin(), encoded.end());
            (*shards[2])[0] ^= 1;
            rejects([&] { decode_shards(config, shards, bytes.size()); });
        }
    }
    for (std::size_t size : {512U, 8192U})
    {
        test_rig rig({raid_layout::raid10, 4});
        byte_buffer payload(size);
        for (auto& byte : payload)
        {
            byte = static_cast<std::uint8_t>(rng());
        }
        {
            auto store = rig.create();
            store.commit(payload);
        }
        rig.restart({0, 3});
        check(
            checkpoint_store::assemble(rig.devices, false).payload() == payload,
            "RAID10 checkpoint survives one loss in each pair"
        );
        rig.restart({1, 3});
        rejects([&] { checkpoint_store::assemble(rig.devices, false); });
    }
    for (auto layout : {raid_layout::mirror, raid_layout::raid5, raid_layout::raid6})
    {
        for (std::uint32_t n = layout == raid_layout::mirror  ? 2
                               : layout == raid_layout::raid5 ? 3
                                                              : 4;
             n <= (layout == raid_layout::mirror ? 2U : 8U);
             ++n)
        {
            raid_config config{layout, n};
            byte_buffer payload(1027);
            for (auto& b : payload)
            {
                b = static_cast<std::uint8_t>(rng());
            }
            auto encoded = encode_shards(config, payload);
            for (std::uint32_t a = 0; a < n; ++a)
            {
                for (std::uint32_t b = a; b < n; ++b)
                {
                    if (a != b && config.parity() < 2)
                    {
                        continue;
                    }
                    std::vector<std::optional<byte_buffer>> shards;
                    for (auto& shard : encoded)
                    {
                        shards.push_back(shard);
                    }
                    shards[a].reset();
                    shards[b].reset();
                    check(decode_shards(config, shards, payload.size()) == payload, "erasure reconstruction");
                }
            }
            std::vector<std::optional<byte_buffer>> bad;
            for (auto& shard : encoded)
            {
                bad.push_back(shard);
            }
            (*bad[0])[0] ^= 1;
            rejects([&] { decode_shards(config, bad, payload.size()); });
            for (std::uint32_t i = 0; i <= config.parity(); ++i)
            {
                bad[i].reset();
            }
            rejects([&] { decode_shards(config, bad, payload.size()); });
        }
    }
}

void store_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        test_rig base(config);
        {
            auto store = base.create();
            store.commit(byte_buffer(600, 1));
            store.commit(byte_buffer(900, 2));
        }
        test_rig control(base);
        auto c = checkpoint_store::assemble(control.devices);
        c.commit(byte_buffer(1100, 3));
        auto events = control.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= events; ++point)
            {
                test_rig cut(base);
                auto store = checkpoint_store::assemble(cut.devices);
                cut.scheduler->plan = fault_plan{point, fault, 23};
                bool ack = false;
                try
                {
                    store.commit(byte_buffer(1100, 3));
                    ack = true;
                }
                catch (const power_cut_event&)
                {
                }
                catch (const error& e)
                {
                    check(e.code == errc::io, "expected injected I/O error");
                }
                if (!ack)
                {
                    rejects([&] { store.commit(byte_buffer(100, 9)); });
                }
                std::vector<std::set<std::uint32_t>> losses{{}};
                for (std::uint32_t i = 0; i < config.members; ++i)
                {
                    losses.push_back({i});
                    if (config.parity() == 2)
                    {
                        for (std::uint32_t j = i + 1; j < config.members; ++j)
                        {
                            losses.push_back({i, j});
                        }
                    }
                }
                for (const auto& missing : losses)
                {
                    cut.restart(missing);
                    auto recovered = checkpoint_store::assemble(cut.devices);
                    auto data = recovered.payload();
                    check(
                        data == byte_buffer(1100, 3) || (!ack && data == byte_buffer(900, 2)),
                        "crash must recover atomic acknowledged prefix"
                    );
                    auto again = checkpoint_store::assemble(cut.devices);
                    check(again.payload() == data, "idempotent recovery");
                    if (!missing.empty())
                    {
                        check(!recovered.writable(), "degraded write refusal");
                    }
                    ++scenarios;
                }
            }
        }
        base.restart();
        auto store = checkpoint_store::assemble(base.devices);
        store.scrub();
        auto duplicate = base.devices;
        duplicate.push_back(duplicate.front());
        rejects([&] { checkpoint_store::assemble(duplicate); });
        auto stale = std::make_shared<media_image>(*base.media[0]);
        store.commit(byte_buffer(700, 4));
        base.media[0] = stale;
        base.restart();
        auto degraded = checkpoint_store::assemble(base.devices);
        check(
            !degraded.writable() && degraded.payload() == byte_buffer(700, 4),
            "stale member cannot authorize writes"
        );
        rejects([&] { degraded.commit(byte_buffer(1)); });
    }
    std::cout << "  " << scenarios << " crash/member-loss recovery scenarios\n";
}

void corrupt_store_tests()
{
    test_rig rig({raid_layout::raid5, 3});
    auto store = rig.create();
    store.commit(byte_buffer(512, 7));
    store.commit(byte_buffer(512, 8));
    auto offset = checkpoint_store::page_size + 200;
    rig.media[0]->bytes[offset] ^= 1;
    rig.restart();
    auto repaired_read = checkpoint_store::assemble(rig.devices);
    check(repaired_read.payload() == byte_buffer(512, 8), "checksum erasure recovery");
    rejects([&] { repaired_read.scrub(); });
    rig.media[1]->bytes[offset] ^= 1;
    rig.restart();
    rejects([&] { checkpoint_store::assemble(rig.devices); });
    // An unrecognized extra disk is never silently enrolled.
    test_rig other({raid_layout::mirror, 2});
    auto os = other.create();
    os.commit(byte_buffer(4));
    rig.devices.push_back(other.devices[0]);
    rejects([&] { checkpoint_store::assemble(rig.devices); });
    test_rig future({raid_layout::mirror, 2});
    {
        auto s = future.create();
        s.commit(byte_buffer(512, 1));
        s.commit(byte_buffer(512, 2));
    }
    auto record = unframe(std::span(future.media[0]->bytes).first(checkpoint_store::page_size));
    decoder cert{record};
    check(cert.u8() == 2, "certificate fixture");
    auto descriptor = cert.blob();
    decoder d{descriptor};
    (void)d.string();
    (void)d.u8();
    (void)d.u32();
    (void)d.u64();
    (void)d.u64();
    descriptor[d.pos] |= 0x80; // Valid CRC, but a future incompatible feature.
    encoder newer;
    newer.u8(2);
    newer.blob(descriptor);
    auto encoded = frame(newer.bytes);
    std::copy(encoded.begin(), encoded.end(), future.media[0]->bytes.begin());
    future.restart();
    bool unsupported = false;
    try
    {
        checkpoint_store::assemble(future.devices);
    }
    catch (const error& e)
    {
        unsupported = e.code == errc::unsupported;
    }
    check(unsupported, "unknown committed features must not fall back to an older generation");
}

std::vector<std::shared_ptr<media_image>> copy_images(const std::vector<std::shared_ptr<media_image>>& source)
{
    std::vector<std::shared_ptr<media_image>> out;
    for (const auto& image : source)
    {
        out.push_back(std::make_shared<media_image>(*image));
    }
    return out;
}

std::vector<std::shared_ptr<storage_device>> connect_images(
    const std::vector<std::shared_ptr<media_image>>& images,
    const std::shared_ptr<simulation_scheduler>& scheduler,
    const std::set<std::string>& missing = {}
)
{
    std::vector<std::shared_ptr<storage_device>> devices;
    for (const auto& image : images)
    {
        if (!missing.contains(image->identity))
        {
            devices.push_back(std::make_shared<memory_device>(image, scheduler));
        }
    }
    return devices;
}

void complete_maintenance(checkpoint_store& store, std::size_t chunk = 512)
{
    for (std::size_t steps = 0; store.maintenance(); ++steps)
    {
        check(steps < 1000, "rebuild must make bounded progress");
        store.step_maintenance(chunk);
    }
}

void maintenance_tests()
{
    for (auto config : layouts)
    {
        test_rig rig(config);
        {
            auto s = rig.create();
            s.commit(byte_buffer(2048, 21));
            s.commit(byte_buffer(2048, 25));
        }
        auto images = rig.media;
        images.push_back(std::make_shared<media_image>("replacement", checkpoint_store::media_size));
        auto scheduler = std::make_shared<simulation_scheduler>();
        auto surviving = connect_images(rig.media, scheduler, {"disk-0"});
        auto store = checkpoint_store::assemble(surviving);
        auto destination = std::make_shared<memory_device>(images.back(), scheduler);
        store.begin_replacement({{0, destination}});
        check(store.maintenance().has_value() && !store.writable(), "replacement intent freezes writes");
        rejects([&] { store.commit(byte_buffer(1)); });
        rejects([&] { store.step_maintenance(0); });
        store.step_maintenance(512);
        store =
            checkpoint_store::assemble(connect_images(images, std::make_shared<simulation_scheduler>(), {"disk-0"}));
        check(store.maintenance().has_value(), "HDD-only replacement intent recovery");
        complete_maintenance(store);
        check(
            store.members()[0] == "replacement" && store.membership_epoch() == 1 && store.writable(),
            "verified replacement promotion"
        );
        store.scrub();
        store.commit(byte_buffer(2048, 27));
        auto reattached = checkpoint_store::assemble(connect_images(images, std::make_shared<simulation_scheduler>()));
        check(
            reattached.writable() && reattached.payload() == byte_buffer(2048, 27),
            "retired member cannot resurrect old data"
        );
        for (const auto& id : reattached.members())
        {
            auto degraded = checkpoint_store::assemble(
                connect_images(images, std::make_shared<simulation_scheduler>(), {"disk-0", id})
            );
            check(
                degraded.payload() == byte_buffer(2048, 27) && !degraded.writable(),
                "replacement restores member-loss protection"
            );
        }
        auto next_image = std::make_shared<media_image>("replacement-again", checkpoint_store::media_size);
        images.push_back(next_image);
        reattached.begin_replacement(
            {{0, std::make_shared<memory_device>(next_image, std::make_shared<simulation_scheduler>())}}
        );
        complete_maintenance(reattached);
        auto twice = checkpoint_store::assemble(connect_images(images, std::make_shared<simulation_scheduler>()));
        check(
            twice.membership_epoch() == 2 && twice.payload() == byte_buffer(2048, 27) && twice.writable(),
            "repeated membership changes with stale disks attached"
        );

        test_rig repair(config);
        std::shared_ptr<media_image> stale;
        {
            auto s = repair.create();
            s.commit(byte_buffer(1024, 31));
            stale = std::make_shared<media_image>(*repair.media[0]);
            s.commit(byte_buffer(1024, 33));
        }
        repair.media[0] = stale;
        repair.restart();
        auto stale_store = checkpoint_store::assemble(repair.devices);
        check(!stale_store.writable(), "stale member initially read-only");
        stale_store.begin_repair();
        complete_maintenance(stale_store);
        check(
            stale_store.writable() && stale_store.membership_epoch() == 0
                && stale_store.payload() == byte_buffer(1024, 33),
            "same-roster repair restores protection"
        );
        stale_store.scrub();
        // A completed task leaves its final journal pages behind. A new task
        // must supersede those pages even before its second progress record.
        stale_store.begin_repair();
        stale_store =
            checkpoint_store::assemble(connect_images(repair.media, std::make_shared<simulation_scheduler>()));
        check(stale_store.maintenance().has_value(), "consecutive repair intent survives restart");
        complete_maintenance(stale_store);
        stale_store.scrub();
    }
    test_rig rig({raid_layout::raid6, 4});
    {
        auto s = rig.create();
        s.commit(byte_buffer(8192, 47));
    }
    auto images = rig.media;
    auto scheduler = std::make_shared<simulation_scheduler>();
    images.push_back(std::make_shared<media_image>("new-a", checkpoint_store::media_size));
    images.push_back(std::make_shared<media_image>("new-b", checkpoint_store::media_size));
    auto store = checkpoint_store::assemble(connect_images(rig.media, scheduler, {"disk-0", "disk-1"}));
    store.begin_replacement(
        {{0, std::make_shared<memory_device>(images[4], scheduler)},
         {1, std::make_shared<memory_device>(images[5], scheduler)}}
    );
    complete_maintenance(store, 1024);
    for (std::size_t a = 0; a < 4; ++a)
    {
        for (std::size_t b = a + 1; b < 4; ++b)
        {
            auto degraded = checkpoint_store::assemble(connect_images(
                images,
                std::make_shared<simulation_scheduler>(),
                {"disk-0", "disk-1", store.members()[a], store.members()[b]}
            ));
            check(degraded.payload() == byte_buffer(8192, 47), "RAID6 two replacements restore two-erasure budget");
        }
    }
}

void maintenance_step_restarts()
{
    for (auto config : layouts)
    {
        for (bool replacement : {false, true})
        {
            test_rig rig(config);
            byte_buffer expected(2048, 57);
            {
                auto s = rig.create();
                s.commit(expected);
            }
            auto images = rig.media;
            std::set<std::string> missing;
            if (replacement)
            {
                images.push_back(std::make_shared<media_image>("step-replacement", checkpoint_store::media_size));
                missing.insert("disk-0");
            }
            {
                auto schedule = std::make_shared<simulation_scheduler>();
                auto s = checkpoint_store::assemble(connect_images(rig.media, schedule, missing));
                if (replacement)
                {
                    s.begin_replacement({{0, std::make_shared<memory_device>(images.back(), schedule)}});
                }
                else
                {
                    s.begin_repair();
                }
            }
            for (unsigned step = 0;; ++step)
            {
                check(step < 100, "single-step maintenance must terminate across repeated process restarts");
                auto s = checkpoint_store::assemble(
                    connect_images(images, std::make_shared<simulation_scheduler>(), missing)
                );
                check(s.payload() == expected, "each one-step restart preserves the committed payload");
                if (!s.maintenance())
                {
                    check(s.healthy() && s.writable(), "certificate-based resumption reaches all-member publication");
                    if (replacement)
                    {
                        check(s.members()[0] == "step-replacement", "single-step replacement publishes the new roster");
                    }
                    s.scrub();
                    break;
                }
                s.step_maintenance(512);
            }
        }
    }
}

void maintenance_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        test_rig rig(config);
        {
            auto s = rig.create();
            s.commit(byte_buffer(1024, 51));
            s.commit(byte_buffer(2048, 55));
        }
        auto images = rig.media;
        images.push_back(std::make_shared<media_image>("new-member", checkpoint_store::media_size));
        {
            auto scheduler = std::make_shared<simulation_scheduler>();
            auto s = checkpoint_store::assemble(connect_images(rig.media, scheduler, {"disk-0"}));
            s.begin_replacement({{0, std::make_shared<memory_device>(images.back(), scheduler)}});
        }
        auto control_images = copy_images(images);
        auto control_scheduler = std::make_shared<simulation_scheduler>();
        auto control = checkpoint_store::assemble(connect_images(control_images, control_scheduler, {"disk-0"}));
        complete_maintenance(control, 1024);
        auto events = control_scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= events; ++point)
            {
                auto cut_images = copy_images(images);
                auto schedule = std::make_shared<simulation_scheduler>();
                bool acknowledged = false;
                {
                    auto s = checkpoint_store::assemble(connect_images(cut_images, schedule, {"disk-0"}));
                    schedule->plan = fault_plan{point, fault, 41};
                    try
                    {
                        complete_maintenance(s, 1024);
                        acknowledged = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected maintenance I/O error");
                    }
                }
                auto recovered =
                    checkpoint_store::assemble(connect_images(cut_images, std::make_shared<simulation_scheduler>()));
                check(recovered.payload() == byte_buffer(2048, 55), "rebuild crash preserves authoritative payload");
                if (acknowledged)
                {
                    check(
                        recovered.membership_epoch() == 1 && recovered.writable(),
                        "acknowledged replacement survives crash"
                    );
                }
                complete_maintenance(recovered, 1024);
                check(
                    recovered.membership_epoch() == 1 && recovered.writable(),
                    "interrupted replacement resumes to completion"
                );
                for (const auto& missing : recovered.members())
                {
                    auto degraded = checkpoint_store::assemble(
                        connect_images(cut_images, std::make_shared<simulation_scheduler>(), {"disk-0", missing})
                    );
                    check(degraded.payload() == byte_buffer(2048, 55), "rebuild completion survives member loss");
                }
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " interrupted replacement/resume scenarios\n";
}

void corrupt_rebuild_progress()
{
    test_rig rig({raid_layout::mirror, 2});
    {
        auto s = rig.create();
        s.commit(byte_buffer(4096, 63));
    }
    auto images = rig.media;
    images.push_back(std::make_shared<media_image>("destination", checkpoint_store::media_size));
    auto scheduler = std::make_shared<simulation_scheduler>();
    auto s = checkpoint_store::assemble(connect_images(rig.media, scheduler, {"disk-0"}));
    s.begin_replacement({{0, std::make_shared<memory_device>(images.back(), scheduler)}});
    s.step_maintenance(512);
    s.step_maintenance(512);
    s.step_maintenance(512);
    // Generation 2 uses bank zero. A durable cursor must not trust this prefix.
    images.back()->bytes[checkpoint_store::page_size + 100] ^= 1;
    s = checkpoint_store::assemble(connect_images(images, std::make_shared<simulation_scheduler>(), {"disk-0"}));
    complete_maintenance(s, 512);
    check(s.writable() && s.payload() == byte_buffer(4096, 63), "corrupt copied prefix is reconstructed again");
}

struct native_rig
{
    test_rig metadata;
    std::vector<std::shared_ptr<zoned_media_image>> media;
    std::vector<std::shared_ptr<zoned_device>> devices;

    explicit native_rig(raid_config config, std::uint32_t sector = 512, std::uint32_t zones = 4)
        : metadata(config, checkpoint_store::media_size + 1024 * 1024)
    {
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            media.push_back(
                std::make_shared<zoned_media_image>(
                    "disk-" + std::to_string(i),
                    physical_geometry{sector, 32, 28, 2, 4},
                    zones
                )
            );
        }
        restart();
    }

    native_rig(const native_rig& other)
        : metadata(other.metadata)
    {
        for (const auto& m : other.media)
        {
            media.push_back(std::make_shared<zoned_media_image>(*m));
        }
        restart();
    }

    void restart(const std::set<std::uint32_t>& missing = {})
    {
        metadata.restart(missing);
        devices.clear();
        for (std::uint32_t i = 0; i < media.size(); ++i)
        {
            if (!missing.contains(i))
            {
                devices.push_back(std::make_shared<memory_zoned_device>(media[i], metadata.scheduler));
            }
        }
    }
};

struct native_replacement_rig
{
    native_rig base;
    std::map<std::uint32_t, std::shared_ptr<media_image>> replacement_metadata;
    std::map<std::uint32_t, std::shared_ptr<zoned_media_image>> replacement_data;
    std::map<std::uint32_t, stripe_replacement> replacements;
    std::vector<std::shared_ptr<storage_device>> metadata;
    std::vector<std::shared_ptr<zoned_device>> data;

    explicit native_replacement_rig(const native_rig& source)
        : base(source)
    {
        for (std::uint32_t slot = 0; slot < base.metadata.config.parity(); ++slot)
        {
            auto id = "replacement-" + std::to_string(slot);
            replacement_metadata.emplace(
                slot,
                std::make_shared<media_image>(id, checkpoint_store::media_size + 1024 * 1024)
            );
            replacement_data.emplace(
                slot,
                std::make_shared<zoned_media_image>(
                    id,
                    base.media[slot]->geometry,
                    static_cast<std::uint32_t>(base.media[slot]->zones.size())
                )
            );
        }
        restart();
    }

    native_replacement_rig(const native_replacement_rig& source)
        : base(source.base)
    {
        for (const auto& [slot, media] : source.replacement_metadata)
        {
            replacement_metadata.emplace(slot, std::make_shared<media_image>(*media));
        }
        for (const auto& [slot, media] : source.replacement_data)
        {
            replacement_data.emplace(slot, std::make_shared<zoned_media_image>(*media));
        }
        restart();
    }

    void restart(const std::set<std::string>& missing = {})
    {
        base.restart();
        metadata.clear();
        data.clear();
        replacements.clear();
        for (const auto& d : base.metadata.devices)
        {
            if (!missing.contains(d->identity()))
            {
                metadata.push_back(d);
            }
        }
        for (const auto& d : base.devices)
        {
            if (!missing.contains(d->identity()))
            {
                data.push_back(d);
            }
        }
        for (const auto& [slot, media] : replacement_metadata)
        {
            auto m = std::make_shared<memory_device>(media, base.metadata.scheduler);
            auto d = std::make_shared<memory_zoned_device>(replacement_data.at(slot), base.metadata.scheduler);
            replacements.emplace(slot, stripe_replacement{m, d});
            if (!missing.contains(media->identity))
            {
                metadata.push_back(m);
                data.push_back(d);
            }
        }
    }

    std::unique_ptr<stripe_array> open(bool repair_metadata = false)
    {
        auto store = checkpoint_store::assemble(metadata);
        if (repair_metadata && !store.maintenance() && !store.healthy())
        {
            store.begin_repair();
            complete_maintenance(store);
        }
        return std::make_unique<stripe_array>(std::move(store), data);
    }
};

void finish_native_rebuild(stripe_array& array)
{
    for (unsigned step = 0; step < 1000; ++step)
    {
        if (array.step_rebuild(1024))
        {
            return;
        }
    }
    throw std::runtime_error("native rebuild failed to terminate");
}

bool advance_native_rebuild(stripe_array& array)
{
    auto sequence = array.checkpoint_sequence();
    auto enrolled = array.writable();
    for (unsigned step = 0; step < 1000; ++step)
    {
        if (array.step_rebuild(1024))
        {
            return true;
        }
        if (!enrolled || array.checkpoint_sequence() != sequence)
        {
            return false;
        }
    }
    throw std::runtime_error("native rebuild failed to reach a checkpoint");
}

void native_replacement_tests()
{
    for (auto config : layouts)
    {
        for (bool failed : {false, true})
        {
            native_rig source(config);
            auto stripe = config.data_members() * 1024;
            byte_buffer first(stripe * 3 + 512, 121), second(stripe + 512, 123);
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, first);
                a.manage(0, zone_op::finish);
                a.append(1, second);
            }
            native_replacement_rig rig(source);
            std::set<std::uint32_t> missing;
            if (failed)
            {
                for (const auto& [slot, replacement] : rig.replacements)
                {
                    (void)replacement;
                    missing.insert(slot);
                }
            }
            rig.base.restart(missing);
            {
                stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                a.begin_replacement(rig.replacements);
                check(!a.writable() && !a.redundancy_restored(), "native enrollment freezes only metadata handoff");
                while (!a.writable())
                {
                    check(!a.step_rebuild(1024), "metadata enrollment is not native rebuild completion");
                }
                check(
                    a.rebuild_status().has_value() && !a.redundancy_restored(),
                    "new metadata membership remains explicitly rebuilding"
                );
                for (unsigned step = 0; step < 3; ++step)
                {
                    check(!a.step_rebuild(1024), "native rebuild has bounded data-copy steps");
                    a.append(1, byte_buffer(512, static_cast<std::uint8_t>(131 + step)));
                    second.insert(second.end(), 512, static_cast<std::uint8_t>(131 + step));
                    auto reports = a.report_zones();
                    check(
                        a.read(reports[1].start, static_cast<std::uint32_t>(second.size() / 512)) == second,
                        "foreground I/O continues during another zone's rebuild"
                    );
                }
                a.pause_rebuild(true);
                auto before = rig.base.metadata.scheduler->events;
                check(
                    !a.step_rebuild(1024) && before == rig.base.metadata.scheduler->events,
                    "paused native rebuild issues no writes"
                );
            }
            rig.restart();
            {
                auto a = rig.open();
                check(
                    a->rebuild_status().has_value() && a->rebuild_status()->paused,
                    "native rebuild pause/progress survives restart"
                );
                a->pause_rebuild(false);
                finish_native_rebuild(*a);
                a->scrub();
                check(a->redundancy_restored(), "native rebuild restores complete redundancy");
            }
            std::vector<std::string> current;
            for (std::uint32_t slot = 0; slot < config.members; ++slot)
            {
                current.push_back(
                    rig.replacement_metadata.contains(slot) ? rig.replacement_metadata.at(slot)->identity
                                                            : rig.base.metadata.media[slot]->identity
                );
            }
            for (std::uint32_t i = 0; i < config.members; ++i)
            {
                for (std::uint32_t j = i; j < (config.parity() == 2 ? config.members : i + 1); ++j)
                {
                    rig.restart({current[i], current[j]});
                    auto a = rig.open();
                    auto reports = a->report_zones();
                    check(
                        a->read(0, static_cast<std::uint32_t>(first.size() / 512)) == first
                            && a->read(reports[1].start, static_cast<std::uint32_t>(second.size() / 512)) == second,
                        "completed native replacement survives advertised member losses including replicated tails"
                    );
                }
            }
        }
    }
}

void native_replacement_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig source(config);
        auto stripe = config.data_members() * 1024;
        byte_buffer expected(stripe * 2 + 512, 151);
        {
            stripe_array a(source.metadata.create(), source.devices, 2, 1024);
            a.append(0, expected);
            a.manage(0, zone_op::finish);
            a.append(1, byte_buffer(512, 153));
        }
        native_replacement_rig enrolled(source);
        {
            stripe_array a(checkpoint_store::assemble(enrolled.base.metadata.devices), enrolled.base.devices);
            a.begin_replacement(enrolled.replacements);
        }
        auto begin_events = enrolled.base.metadata.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= begin_events; ++point)
            {
                native_replacement_rig cut(source);
                bool ack = false;
                {
                    stripe_array a(checkpoint_store::assemble(cut.base.metadata.devices), cut.base.devices);
                    cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        a.begin_replacement(cut.replacements);
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected initial native intent I/O error");
                    }
                }
                cut.restart();
                auto a = cut.open(true);
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                    "first native intent cannot orphan old data or new destination"
                );
                if (ack)
                {
                    check(a->rebuild_status().has_value(), "acknowledged native intent persists");
                }
                if (!a->rebuild_status())
                {
                    a.reset();
                    a = std::make_unique<stripe_array>(
                        checkpoint_store::assemble(cut.base.metadata.devices),
                        cut.base.devices
                    );
                    a->begin_replacement(cut.replacements);
                }
                finish_native_rebuild(*a);
                a->scrub();
                ++scenarios;
            }
        }
        // Each stop in the annotated metadata handoff must expose either the
        // old membership or the new membership carrying its rebuild marker.
        native_replacement_rig handoff(enrolled);
        {
            auto a = handoff.open();
            while (!a->writable())
            {
                a->step_rebuild(1024);
            }
        }
        auto handoff_events = handoff.base.metadata.scheduler->events;
        for (std::size_t point = 0; point <= handoff_events; ++point)
        {
            native_replacement_rig cut(enrolled);
            {
                auto a = cut.open();
                cut.base.metadata.scheduler->plan = fault_plan{point, fault_kind::crash_after, 0};
                try
                {
                    while (!a->writable())
                    {
                        a->step_rebuild(1024);
                    }
                }
                catch (const power_cut_event&)
                {
                }
            }
            cut.restart();
            auto a = cut.open(true);
            check(
                a->rebuild_status().has_value() && !a->redundancy_restored(),
                "interrupted enrollment cannot claim completed data rebuild"
            );
            check(
                a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                "annotated enrollment preserves acknowledged native data"
            );
            finish_native_rebuild(*a);
            a->scrub();
            ++scenarios;
        }
        auto copying = std::make_unique<native_replacement_rig>(handoff);
        // Exercise each independent data/tail/completion step. Durable physical
        // prefixes, not the journal's numeric cursor, determine safe resumption.
        for (unsigned phase = 0; phase < 16; ++phase)
        {
            native_replacement_rig control(*copying);
            bool finished;
            {
                auto a = control.open();
                finished = advance_native_rebuild(*a);
            }
            auto events = control.base.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_replacement_rig cut(*copying);
                    bool ack = false;
                    {
                        auto a = cut.open();
                        cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            (void)advance_native_rebuild(*a);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected injected native rebuild I/O error");
                        }
                        if (!ack)
                        {
                            rejects([&] { a->append(1, byte_buffer(512)); });
                        }
                    }
                    cut.restart();
                    {
                        auto a = cut.open(true);
                        auto zones = a->report_zones();
                        check(
                            a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected
                                && a->read(zones[1].start, 1) == byte_buffer(512, 153),
                            "native rebuild fault preserves independent acknowledged-data oracle"
                        );
                        if (a->rebuild_status())
                        {
                            finish_native_rebuild(*a);
                        }
                        check(a->redundancy_restored(), "resumed native rebuild completes");
                        a->scrub();
                    }
                    // Lose every original survivor: for these minimal-width
                    // layouts this stresses the newly rebuilt data and tails.
                    std::set<std::string> losses;
                    for (std::uint32_t i = config.members - config.parity(); i < config.members; ++i)
                    {
                        losses.insert(cut.base.metadata.media[i]->identity);
                    }
                    cut.restart(losses);
                    auto a = cut.open();
                    check(
                        a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                        "resumed native replacement restores data failure budget"
                    );
                    ++scenarios;
                }
            }
            copying = std::make_unique<native_replacement_rig>(control);
            if (finished)
            {
                break;
            }
            check(phase < 15, "bounded native rebuild fixture must terminate");
        }
    }
    std::cout << "  " << scenarios << " interrupted native enrollment/data/tail rebuild scenarios\n";
}

void native_replacement_interference()
{
    for (auto config : layouts)
    {
        native_rig source(config);
        auto stripe = config.data_members() * 1024;
        {
            stripe_array a(source.metadata.create(), source.devices, 2, 1024);
            a.append(0, byte_buffer(stripe * 3 + 512, 161));
        }
        native_replacement_rig rig(source);
        {
            stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
            a.begin_replacement(rig.replacements);
            while (!a.writable())
            {
                a.step_rebuild(1024);
            }
            a.step_rebuild(1024); // Destination has a durable partial prefix.
            a.manage(0, zone_op::reset);
            a.append(1, byte_buffer(stripe * 2, 163)); // May reuse the former physical band.
            a.append(0, byte_buffer(512, 167));
        }
        rig.restart();
        // The numeric cursor is an untrusted hint even when its journal frame
        // is valid; reassembly must verify actual bytes and current ownership.
        {
            auto store = checkpoint_store::assemble(rig.metadata);
            auto payload = store.payload();
            std::fill(payload.end() - 9, payload.end() - 1, 0xff);
            store.commit(payload);
        }
        rig.restart();
        {
            auto a = rig.open();
            finish_native_rebuild(*a);
            auto zones = a->report_zones();
            check(
                a->read(0, 2) ==
                        [&]
                        {
                            byte_buffer b(1024);
                            std::fill_n(b.begin(), 512, 167);
                            return b;
                        }()
                    && a->read(zones[1].start, stripe * 2 / 512) == byte_buffer(stripe * 2, 163),
                "rebuild revalidates generation/band ownership after foreground reset and reuse"
            );
            a->scrub();
        }
        // A corrupt durable copied prefix must be reconstructed, not trusted
        // because an earlier step reported success.
        native_replacement_rig damaged(source);
        {
            stripe_array a(checkpoint_store::assemble(damaged.base.metadata.devices), damaged.base.devices);
            a.begin_replacement(damaged.replacements);
            while (!a.writable())
            {
                a.step_rebuild(1024);
            }
            a.step_rebuild(1024);
        }
        damaged.replacement_data.at(0)->data->bytes[0] ^= 0x7f;
        damaged.restart();
        {
            auto a = damaged.open();
            finish_native_rebuild(*a);
            check(
                a->read(0, stripe * 3 / 512) == byte_buffer(stripe * 3, 161),
                "corrupt replacement prefix is reset and rebuilt"
            );
            a->scrub();
        }
    }
}

void native_replacement_foreground_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig source(config);
        auto stripe = config.data_members() * 1024;
        byte_buffer initial(stripe * 3 + 512, 173), appended(stripe + 512, 179);
        {
            stripe_array a(source.metadata.create(), source.devices, 2, 1024);
            a.append(0, initial);
            a.append(1, byte_buffer(512, 181));
        }
        native_replacement_rig base(source);
        {
            stripe_array a(checkpoint_store::assemble(base.base.metadata.devices), base.base.devices);
            a.begin_replacement(base.replacements);
            while (!a.writable())
            {
                a.step_rebuild(1024);
            }
            a.step_rebuild(1024);
        }
        for (unsigned op = 0; op < 3; ++op)
        {
            auto act = [&](stripe_array& a)
            {
                if (!op)
                {
                    a.append(0, appended);
                }
                else
                {
                    a.manage(0, op == 1 ? zone_op::reset : zone_op::finish);
                }
            };
            native_replacement_rig control(base);
            {
                auto a = control.open();
                act(*a);
            }
            auto events = control.base.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_replacement_rig cut(base);
                    bool ack = false;
                    {
                        auto a = cut.open();
                        cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(*a);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected foreground-during-rebuild I/O error");
                        }
                    }
                    cut.restart();
                    byte_buffer recovered_bytes;
                    {
                        auto a = cut.open(true);
                        auto zones = a->report_zones();
                        auto old_value = initial, new_value = op == 1 ? byte_buffer{} : initial;
                        if (!op)
                        {
                            new_value.insert(new_value.end(), appended.begin(), appended.end());
                        }
                        old_value.resize(static_cast<std::size_t>(zones[0].length * 512));
                        new_value.resize(old_value.size());
                        recovered_bytes = a->read(0, static_cast<std::uint32_t>(zones[0].length));
                        check(
                            recovered_bytes == old_value || recovered_bytes == new_value,
                            "foreground mutation during rebuild exposes atomic old/new bytes"
                        );
                        if (ack)
                        {
                            check(
                                recovered_bytes == new_value && (op != 2 || zones[0].state == zone_state::full),
                                "acknowledged foreground mutation survives interrupted rebuild"
                            );
                        }
                        check(
                            a->read(zones[1].start, 1) == byte_buffer(512, 181),
                            "rebuilding foreground failure isolates another zone"
                        );
                        if (a->rebuild_status())
                        {
                            finish_native_rebuild(*a);
                        }
                        a->scrub();
                    }
                    std::set<std::string> missing;
                    for (std::uint32_t i = config.members - config.parity(); i < config.members; ++i)
                    {
                        missing.insert(cut.base.metadata.media[i]->identity);
                    }
                    cut.restart(missing);
                    auto a = cut.open();
                    check(
                        a->read(0, static_cast<std::uint32_t>(recovered_bytes.size() / 512)) == recovered_bytes,
                        "foreground recovery followed by completed replacement restores member-loss tolerance"
                    );
                    ++scenarios;
                }
            }
        }
    }
    std::cout << "  " << scenarios << " foreground append/reset/finish faults during native rebuild\n";
}

void native_replacement_resources()
{
    for (auto config : layouts)
    {
        for (bool owned : {false, true})
        {
            native_rig source(config);
            auto stripe = config.data_members() * 1024;
            for (auto& media : source.media)
            {
                media =
                    std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 32, 28, 1, 4}, 4);
            }
            source.restart();
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, byte_buffer(stripe * 3 + 512, 191));
                a.manage(0, zone_op::close);
                a.append(1, byte_buffer(stripe + 512, 193));
                a.manage(1, zone_op::close);
            }
            native_replacement_rig rig(source);
            {
                stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                a.begin_replacement(rig.replacements);
                while (!a.writable())
                {
                    a.step_rebuild(1024);
                }
                a.step_rebuild(1024);
                // Model the open destination left by an interrupted foreground write
                // or spare-band remap. There is only one physical open-zone slot.
                auto target = rig.replacements.at(0).data;
                target->write(std::uint64_t(owned ? 1 : 3) * 32 * 512, byte_buffer(1024, 197));
                target->flush();
            }
            rig.restart();
            auto a = rig.open();
            finish_native_rebuild(*a);
            a->scrub();
            auto reports = a->report_zones();
            check(
                a->read(0, (stripe * 3 + 512) / 512) == byte_buffer(stripe * 3 + 512, 191)
                    && a->read(reports[1].start, (stripe + 512) / 512) == byte_buffer(stripe + 512, 193),
                "native rebuild releases interrupted open-zone resources before continuing"
            );
        }
    }
}

struct native_io_counts
{
    std::function<void()> before_write;
    bool subrange_reads = false, shared_flush = false, bad_shard = false;
    std::size_t corrupt_subrange_bytes = 0;
    std::size_t data_flushes = 0, reads = 0;
    std::size_t read = 0, written = 0, largest = 0, commands = 0, full_reports = 0;
};

class counted_zoned_device final : public zoned_device
{
    std::shared_ptr<zoned_device> device_;
    std::shared_ptr<native_io_counts> counts_;

public:
    counted_zoned_device(std::shared_ptr<zoned_device> device, std::shared_ptr<native_io_counts> counts)
        : device_(std::move(device))
        , counts_(std::move(counts))
    {
    }

    const std::string& identity() const override
    {
        return device_->identity();
    }

    std::uint64_t size() const override
    {
        return device_->size();
    }

    const physical_geometry& geometry() const override
    {
        return device_->geometry();
    }

    std::vector<physical_zone> report_zones() const override
    {
        ++counts_->full_reports;
        return device_->report_zones();
    }

    physical_zone report_zone(std::uint32_t index) const override
    {
        return device_->report_zone(index);
    }

    std::map<std::uint32_t, physical_zone> nonempty_zones() const override
    {
        return device_->nonempty_zones();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        ++counts_->reads;
        counts_->read += length;
        counts_->largest = std::max(counts_->largest, length);
        auto data = device_->read(offset, length);
        if ((counts_->corrupt_subrange_bytes && length == counts_->corrupt_subrange_bytes) || counts_->bad_shard)
        {
            data.back() ^= 1;
        }
        return data;
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        if (counts_->before_write)
        {
            counts_->before_write();
        }
        counts_->written += bytes.size();
        counts_->largest = std::max(counts_->largest, bytes.size());
        device_->write(offset, bytes);
    }

    bool concurrent_reads() const override
    {
        return counts_->subrange_reads;
    }

    const void* flush_domain() const override
    {
        return counts_->shared_flush ? device_.get() : nullptr;
    }

    void flush() override
    {
        ++counts_->data_flushes;
        device_->flush();
    }

    void manage_zone(std::uint32_t zone, zone_op operation) override
    {
        ++counts_->commands;
        device_->manage_zone(zone, operation);
    }
};

void native_stripe_stream_tests()
{
    native_rig rig({raid_layout::stripe, 4});
    auto counts = std::make_shared<native_io_counts>();
    for (auto& d : rig.devices)
    {
        d = std::make_shared<counted_zoned_device>(d, counts);
    }
    const std::size_t stripe = 4096;
    byte_buffer expected(6 * stripe + 512);
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = (i / 512 * 43 + i % 251) % 256;
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024, true);
        while (!array.prepare_index_step())
        {
        }
        array.create_volume("data", 2);
        auto lease = array.acquire_volume("data");
        lab::native_write_buffer cache(array, "data", lease);
        check(cache.write(0, std::span(expected).first(stripe), false, false) == 0, "first stripe admits the zone");
        const auto first = array.checkpoint_sequence();
        check(
            cache.write(0, std::span(expected).subspan(stripe, 2 * stripe), true, false) == 8,
            "first volatile append LBA"
        );
        rejects([&] { cache.write(8, byte_buffer(512), false, false); });
        check(array.checkpoint_sequence() == first, "ordinary sequential appends coalesce across requests");
        // Only the admitted prefix is on disk before a barrier.
        native_rig crashed(rig);
        stripe_array old(checkpoint_store::assemble(crashed.metadata.devices), crashed.devices);
        check(
            old.report_volume("data")[0].wp == 8
                && old.read_volume("data", 0, 8) == byte_buffer(expected.begin(), expected.begin() + stripe),
            "lost volatile writes recover at the previous durable pointer"
        );
        check(
            cache.write(24, std::span(expected).subspan(3 * stripe, stripe), false, true) == 24,
            "FUA includes all earlier dirty appends"
        );
        check(array.checkpoint_sequence() == first + 1, "FUA joins stripes, checksums and write pointer in one root");
        {
            native_rig committed(rig);
            stripe_array restored(checkpoint_store::assemble(committed.metadata.devices), committed.devices);
            check(
                restored.report_volume("data")[0].wp == 32
                    && restored.read_volume("data", 0, 32)
                           == byte_buffer(expected.begin(), expected.begin() + 4 * stripe),
                "FUA survives a volatile cache loss"
            );
        }
        cache.write(32, std::span(expected).subspan(4 * stripe), false, false);
        cache.flush();
        check(
            array.checkpoint_sequence() == first + 2,
            "explicit flush joins a partial tail with the sealed stripe checksums"
        );
        counts->read = counts->reads = 0;
        check(
            array.read_volume("data", 0, expected.size() / 512) == expected,
            "full-stripe scatter followed by replicated tail"
        );
        check(
            counts->reads == 4 && counts->read == 6 * stripe,
            "six full stripes require one contiguous read per disk"
        );
        auto slice = array.read_volume("data", 3, 27);
        check(
            slice == byte_buffer(expected.begin() + 1536, expected.begin() + 15360),
            "unaligned logical endpoints across full stripes"
        );
        counts->bad_shard = true;
        rejects([&] { array.read_volume("data", 0, 32); });
        counts->bad_shard = false;
        cache.write(49, byte_buffer(stripe, 91), false, false);
        counts->bad_shard = true;
        rejects([&] { cache.flush(); });
        rejects([&] { cache.flush(); });
    }
    rig.restart();
    stripe_array after(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    check(
        after.report_volume("data")[0].wp == expected.size() / 512
            && after.read_volume("data", 0, expected.size() / 512) == expected,
        "failed data verification fences the cache and preserves the last flushed root"
    );
}

std::unique_ptr<stripe_array> counted_rebuild(
    native_replacement_rig& rig,
    const std::shared_ptr<native_io_counts>& counts
)
{
    rig.restart();
    for (auto& device : rig.data)
    {
        device = std::make_shared<counted_zoned_device>(device, counts);
    }
    return rig.open();
}

void native_replacement_scan_budget()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            for (bool corrupt : {false, true})
            {
                const auto unit = sector * 2, stripe = unit * config.data_members();
                native_rig source(config, sector);
                byte_buffer expected(stripe * 13 + sector);
                for (std::size_t i = 0; i < expected.size(); ++i)
                {
                    expected[i] = static_cast<std::uint8_t>((i * 17 + i / 251) % 256);
                }
                {
                    stripe_array a(source.metadata.create(), source.devices, 2, unit);
                    a.append(0, expected);
                    a.manage(0, zone_op::finish);
                }
                native_replacement_rig rig(source);
                {
                    stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                    a.begin_replacement(rig.replacements);
                    while (!a.writable())
                    {
                        a.step_rebuild(unit);
                    }
                }
                // An interrupted destination can already contain a long durable prefix.
                // Seed from the old physical member rather than from rebuild's decoder.
                for (const auto& [slot, replacement] : rig.replacements)
                {
                    byte_buffer prefix(
                        rig.base.media[slot]->data->bytes.begin(),
                        rig.base.media[slot]->data->bytes.begin() + 10 * unit
                    );
                    if (corrupt && slot == 0)
                    {
                        prefix[7 * unit + 31] ^= 0x71;
                    }
                    replacement.data->write(0, prefix);
                    replacement.data->flush();
                    replacement.data->manage_zone(0, zone_op::close);
                }
                auto counts = std::make_shared<native_io_counts>();
                auto a = counted_rebuild(rig, counts);
                std::size_t scan_steps = 0, steps = 0;
                byte_buffer other;
                while (a->rebuild_status())
                {
                    *counts = {};
                    auto sequence = a->checkpoint_sequence();
                    a->step_rebuild(unit);
                    ++steps;
                    check(
                        counts->read + counts->written <= (config.members + 2) * unit,
                        "rebuild data reads plus writes are bounded independently of zone length"
                    );
                    check(counts->largest <= unit, "rebuild data request obeys one-unit test quantum");
                    check(
                        counts->full_reports == 0,
                        "a rebuild quantum must not request a complete physical zone inventory"
                    );
                    check(
                        counts->commands <= config.parity(),
                        "rebuild cleanup/promotion has a bounded zone-command count"
                    );
                    if (counts->read && !counts->written && sequence == a->checkpoint_sequence())
                    {
                        ++scan_steps;
                    }
                    check(steps < 400, "incremental prefix/source/final verification terminates");
                    if (steps == 4 || steps == 19)
                    {
                        // Read-only scan progress must not be treated as durable proof.
                        a.reset();
                        if (corrupt && steps == 4)
                        {
                            rig.replacement_data.at(0)->data->bytes[0] ^= 0x37;
                        }
                        a = counted_rebuild(rig, counts);
                    }
                    if (steps == 6 || steps == 12)
                    {
                        a->append(1, byte_buffer(sector, 211));
                        other.insert(other.end(), sector, 211);
                    }
                }
                check(scan_steps >= 13, "long prefix and final verification yield to foreground work");
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "budgeted rebuild preserves independent data oracle"
                );
                check(
                    a->read(a->report_zones()[1].start, static_cast<std::uint32_t>(other.size() / sector)) == other,
                    "unrelated foreground writes survive incremental scan restarts"
                );
                a->scrub();
                a.reset();
                std::set<std::string> missing;
                for (std::uint32_t i = config.members - config.parity(); i < config.members; ++i)
                {
                    missing.insert(rig.base.metadata.media[i]->identity);
                }
                rig.restart(missing);
                a = rig.open();
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "budgeted rebuilding restores member-loss tolerance"
                );
            }
        }
    }
}

void native_replacement_scan_mutations()
{
    for (auto config : layouts)
    {
        for (unsigned operation = 0; operation < 5; ++operation)
        {
            auto stripe = config.data_members() * 1024;
            native_rig source(config);
            byte_buffer expected(stripe * 10, 217), other;
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, expected);
            }
            native_replacement_rig rig(source);
            {
                stripe_array a(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
                a.begin_replacement(rig.replacements);
                while (!a.writable())
                {
                    a.step_rebuild(1024);
                }
            }
            auto counts = std::make_shared<native_io_counts>();
            auto a = counted_rebuild(rig, counts);
            bool mutated = false;
            for (unsigned step = 0; a->rebuild_status(); ++step)
            {
                check(step < 400, "scan after foreground mutation terminates");
                *counts = {};
                auto sequence = a->checkpoint_sequence();
                a->step_rebuild(1024);
                if (!mutated && counts->written == 0 && counts->read == config.members * 1024
                    && sequence == a->checkpoint_sequence())
                {
                    // The strict all-member verification has begun but not finished.
                    // Exercise both data-map invalidation and tail-only mutation.
                    check(
                        a->rebuild_status() && !a->rebuild_status()->done[0],
                        "zone remains unpromoted during incremental verification"
                    );
                    if (operation < 2)
                    {
                        byte_buffer added(operation == 0 ? 512 : stripe, 223);
                        a->append(0, added);
                        expected.insert(expected.end(), added.begin(), added.end());
                    }
                    else if (operation == 2)
                    {
                        a->manage(0, zone_op::reset);
                        other = byte_buffer(stripe * 2, 227);
                        a->append(1, other);
                        expected = byte_buffer(stripe + 512, 229);
                        a->append(0, expected);
                    }
                    else if (operation == 3)
                    {
                        a->manage(0, zone_op::finish);
                    }
                    else
                    {
                        a.reset();
                        a = counted_rebuild(rig, counts);
                    }
                    mutated = true;
                }
            }
            check(mutated, "fixture interleaves a foreground mutation inside final verification");
            check(
                a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                "scan tracks current generation, band, sealed stripes and tail"
            );
            if (!other.empty())
            {
                check(
                    a->read(a->report_zones()[1].start, static_cast<std::uint32_t>(other.size() / 512)) == other,
                    "scan never resets a reassigned band"
                );
            }
            a->scrub();
        }
    }
}

std::unique_ptr<stripe_array> block_array(native_rig& rig, bool create = false, bool paged_checksums = false)
{
    if (!create)
    {
        return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    }
    auto array = std::make_unique<stripe_array>(
        rig.metadata.create(),
        rig.devices,
        5,
        2 * rig.media[0]->geometry.block_size,
        paged_checksums
    );
    array->create_volume("block", 5);
    return array;
}

void finish_native_maintenance(stripe_array& array, std::size_t quantum = 1024)
{
    std::size_t steps = 0;
    while (array.maintenance_status())
    {
        array.step_maintenance(quantum);
        check(++steps < 1000, "native scrub/rebalance makes bounded-step progress");
    }
}

std::unique_ptr<stripe_array> reopen_maintenance(native_rig& rig)
{
    rig.restart();
    auto store = checkpoint_store::assemble(rig.metadata.devices);
    if (!store.healthy())
    {
        store.begin_repair();
        complete_maintenance(store);
    }
    return std::make_unique<stripe_array>(std::move(store), rig.devices);
}

void native_maintenance_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
            {
                const auto unit = 2 * sector, stripe = unit * config.data_members();
                native_rig rig(config, sector);
                auto counts = std::make_shared<native_io_counts>();
                for (auto& d : rig.devices)
                {
                    d = std::make_shared<counted_zoned_device>(d, counts);
                }
                auto a = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 3, unit);
                byte_buffer expected(stripe * 8 + sector, 173);
                a->append(0, expected);
                a->append(1, byte_buffer(sector, 181));
                a->begin_maintenance(kind);
                rejects([&] { a->begin_maintenance(kind); });
                rejects([&] { a->grow_pool(1); });
                rejects([&] { a->step_maintenance(unit - 1); });
                for (unsigned i = 0; i < 3; ++i)
                {
                    a->step_maintenance(unit);
                }
                a->pause_maintenance(true);
                auto sequence = a->checkpoint_sequence();
                check(
                    !a->step_maintenance(unit) && a->checkpoint_sequence() == sequence,
                    "paused native maintenance does no work"
                );
                a.reset();
                a = reopen_maintenance(rig);
                check(
                    a->maintenance_status()->paused && a->maintenance_status()->zone == 0,
                    "native maintenance pause and zone survive restart"
                );
                a->pause_maintenance(false);
                // Change the currently scanned generation and another zone between steps.
                a->step_maintenance(unit);
                a->manage(0, zone_op::reset);
                expected.assign(stripe * 5 + sector, 193);
                a->append(0, expected);
                a->step_maintenance(unit);
                a->append(0, byte_buffer(stripe, 197));
                expected.insert(expected.end(), stripe, 197);
                a->append(1, byte_buffer(sector, 199));
                a->manage(0, zone_op::finish);
                a.reset();
                a = reopen_maintenance(rig);
                // Instrument the same source through a new lease after reopening.
                a.reset();
                rig.restart();
                for (auto& d : rig.devices)
                {
                    d = std::make_shared<counted_zoned_device>(d, counts);
                }
                a = std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
                std::size_t steps = 0, reads = 0;
                while (a->maintenance_status())
                {
                    *counts = {};
                    a->step_maintenance(unit);
                    check(
                        counts->read + counts->written <= 3 * config.members * unit,
                        "native maintenance stripe I/O obeys its quantum"
                    );
                    check(
                        counts->largest <= unit && counts->commands <= config.members,
                        "native maintenance request and command bounds"
                    );
                    reads += counts->read;
                    check(++steps < 200, "native maintenance terminates after foreground mutation/restart");
                }
                check(reads > 0 && steps > 5, "long native maintenance yields across stripe quanta");
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "maintenance preserves current generation and appended bytes"
                );
                auto start = a->report_zones()[1].start;
                check(
                    a->read(start, 2) ==
                        [&]
                        {
                            byte_buffer b(sector, 181);
                            b.insert(b.end(), sector, 199);
                            return b;
                        }(),
                    "maintenance isolates concurrent other-zone writes"
                );
                a->scrub();
                a->begin_maintenance(kind);
                a->step_maintenance(unit);
                a->cancel_maintenance();
                a.reset();
                a = reopen_maintenance(rig);
                check(!a->maintenance_status(), "native maintenance cancellation persists");
                check(
                    a->read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "cancellation retains committed contents"
                );
                a->begin_maintenance(kind);
                // Restart after each durable zone checkpoint: no process-local copy
                // cursor is required to advance a persistent job.
                while (a->maintenance_status())
                {
                    auto before = a->checkpoint_sequence();
                    do
                    {
                        a->step_maintenance(unit);
                    } while (a->maintenance_status() && a->checkpoint_sequence() == before);
                    a.reset();
                    a = reopen_maintenance(rig);
                }
                a->scrub();
            }
        }
    }
    for (auto config : layouts)
    {
        native_rig rig(config);
        auto a = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 3, 1024);
        byte_buffer expected(3 * 1024 * config.data_members(), 211);
        a->append(0, expected);
        a->begin_maintenance(stripe_maintenance_kind::rebalance);
        a->step_maintenance(1024);
        a->step_maintenance(1024);
        a->step_maintenance(1024);
        // The source occupies band 0; first scratch is band 1. Corruption after
        // copy/readback must be detected by the separate promotion verification.
        rig.media[0]->data->bytes[32 * 512] ^= 1;
        rejects([&] { a->step_maintenance(1024); });
        a.reset();
        a = reopen_maintenance(rig);
        finish_native_maintenance(*a);
        check(
            a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
            "corrupt uncommitted relocation is discarded after restart"
        );
        a->scrub();
        a->begin_maintenance(stripe_maintenance_kind::scrub);
        auto reports = rig.devices[0]->report_zones();
        std::size_t band = 0;
        while (band < reports.size() && reports[band].wp == 0)
        {
            ++band;
        }
        rig.media[0]->data->bytes[band * 32 * 512] ^= 1;
        rejects([&] { finish_native_maintenance(*a); });
        a.reset();
        a = reopen_maintenance(rig);
        a->repair_zone(0);
        finish_native_maintenance(*a);
        a->scrub();
    }
}

void native_maintenance_preemption()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
        {
            native_rig source(config);
            byte_buffer expected(3 * 1024 * config.data_members() + 512, 229);
            {
                stripe_array a(source.metadata.create(), source.devices, 2, 1024);
                a.append(0, expected);
                a.manage(0, zone_op::finish);
                a.append(1, byte_buffer(512, 233));
                a.begin_maintenance(kind);
                a.step_maintenance(1024);
                a.pause_maintenance(true);
            }
            native_replacement_rig control(source);
            std::set<std::string> missing;
            for (const auto& [slot, replacement] : control.replacements)
            {
                (void)replacement;
                missing.insert(control.base.metadata.media[slot]->identity);
            }
            auto original = [&](native_replacement_rig& rig)
            {
                std::vector<std::shared_ptr<storage_device>> metadata;
                std::vector<std::shared_ptr<zoned_device>> data;
                auto old_identity = [&](const auto& id)
                {
                    return std::any_of(
                        rig.base.metadata.media.begin(),
                        rig.base.metadata.media.end(),
                        [&](const auto& m) { return m->identity == id; }
                    );
                };
                for (const auto& d : rig.metadata)
                {
                    if (old_identity(d->identity()))
                    {
                        metadata.push_back(d);
                    }
                }
                for (const auto& d : rig.data)
                {
                    if (old_identity(d->identity()))
                    {
                        data.push_back(d);
                    }
                }
                return std::make_unique<stripe_array>(checkpoint_store::assemble(metadata), data);
            };
            auto enroll = [&](native_replacement_rig& rig, stripe_array& a)
            {
                a.begin_replacement(rig.replacements);
                while (!a.writable())
                {
                    a.step_rebuild(1024);
                }
            };
            control.restart(missing);
            {
                auto a = original(control);
                enroll(control, *a);
            }
            auto events = control.base.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_replacement_rig cut(source);
                    cut.restart(missing);
                    bool acknowledged = false;
                    {
                        auto a = original(cut);
                        cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            enroll(cut, *a);
                            acknowledged = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected maintenance-preemption fault");
                        }
                    }
                    cut.restart(missing);
                    auto store = checkpoint_store::assemble(cut.metadata);
                    bool all_current = std::all_of(
                        store.members().begin(),
                        store.members().end(),
                        [&](const auto& id)
                        {
                            return std::any_of(
                                cut.metadata.begin(),
                                cut.metadata.end(),
                                [&](const auto& d) { return d->identity() == id; }
                            );
                        }
                    );
                    if (all_current && !store.maintenance() && !store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    auto a = std::make_unique<stripe_array>(std::move(store), cut.data);
                    check(
                        a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                        "replacement preemption preserves maintenance source mapping"
                    );
                    check(
                        a->read(a->report_zones()[1].start, 1) == byte_buffer(512, 233),
                        "preemption preserves another zone"
                    );
                    if (a->rebuild_status())
                    {
                        check(!a->maintenance_status(), "durable replacement supersedes remaining maintenance");
                        finish_native_rebuild(*a);
                        a->scrub();
                        check(
                            a->read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                            "preempted rebuild restores native contents"
                        );
                    }
                    else
                    {
                        check(
                            !acknowledged && a->maintenance_status().has_value(),
                            "unpublished replacement retains prior maintenance job"
                        );
                    }
                    ++scenarios;
                }
            }
        }
    }
    // All logical bands occupied, one spare, one open zone permitted. An
    // unrelated foreground remap must preempt speculative copying to get space.
    for (auto config : layouts)
    {
        native_rig rig(config);
        for (auto& media : rig.media)
        {
            media = std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 32, 28, 1, 4}, 4);
        }
        rig.restart();
        stripe_array a(rig.metadata.create(), rig.devices, 3, 1024);
        auto stripe = 1024 * config.data_members();
        for (std::uint32_t z = 0; z < 3; ++z)
        {
            a.append(z, byte_buffer(2 * stripe, static_cast<std::uint8_t>(241 + z)));
            a.manage(z, zone_op::close);
        }
        a.begin_maintenance(stripe_maintenance_kind::rebalance);
        a.step_maintenance(1024);
        // Force a physical pointer divergence on zone 1, whose band is 1.
        rig.devices[0]->write(32 * 512 + 2048, byte_buffer(512, 249));
        rig.devices[0]->flush();
        a.append(1, byte_buffer(stripe, 251));
        finish_native_maintenance(a);
        a.scrub();
        check(
            a.read(a.report_zones()[1].start + 2 * stripe / 512, stripe / 512) == byte_buffer(stripe, 251),
            "foreground remapping reclaims maintenance scratch at maximum band occupancy"
        );
    }
    std::cout << "  " << scenarios << " native maintenance-to-replacement enrollment fault scenarios\n";
}

void native_maintenance_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
        {
            for (unsigned operation = 0; operation < 4; ++operation)
            {
                native_rig base(config);
                byte_buffer expected(2 * 1024 * config.data_members() + 512, 223);
                {
                    stripe_array a(base.metadata.create(), base.devices, 2, 1024);
                    a.append(0, expected);
                    a.manage(0, zone_op::finish);
                    a.append(1, byte_buffer(512, 227));
                    if (operation)
                    {
                        a.begin_maintenance(kind);
                    }
                }
                auto act = [&](stripe_array& a)
                {
                    if (!operation)
                    {
                        a.begin_maintenance(kind);
                    }
                    else if (operation == 1)
                    {
                        a.pause_maintenance(true);
                    }
                    else if (operation == 2)
                    {
                        a.cancel_maintenance();
                    }
                    else
                    {
                        while (a.maintenance_status())
                        {
                            a.step_maintenance(1024);
                        }
                    }
                };
                native_rig control(base);
                {
                    stripe_array a(checkpoint_store::assemble(control.metadata.devices), control.devices);
                    act(a);
                }
                auto events = control.metadata.scheduler->events;
                for (auto fault :
                     {fault_kind::crash_before,
                      fault_kind::crash_after,
                      fault_kind::torn,
                      fault_kind::dropped,
                      fault_kind::io_error})
                {
                    for (std::size_t point = 0; point <= events; ++point)
                    {
                        native_rig cut(base);
                        bool acknowledged = false;
                        {
                            stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                            cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                            try
                            {
                                act(a);
                                acknowledged = true;
                            }
                            catch (const power_cut_event&)
                            {
                            }
                            catch (const error& e)
                            {
                                check(e.code == errc::io, "expected native maintenance fault");
                            }
                        }
                        std::vector<std::set<std::uint32_t>> losses{{}};
                        for (std::uint32_t i = 0; i < config.members; ++i)
                        {
                            losses.push_back({i});
                            if (config.parity() == 2)
                            {
                                for (std::uint32_t j = i + 1; j < config.members; ++j)
                                {
                                    losses.push_back({i, j});
                                }
                            }
                        }
                        for (const auto& missing : losses)
                        {
                            cut.restart(missing);
                            stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                            check(
                                a.read(0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
                                "maintenance crash/member loss preserves acknowledged data"
                            );
                            check(
                                a.read(a.report_zones()[1].start, 1) == byte_buffer(512, 227),
                                "maintenance crash isolates another zone"
                            );
                            if (acknowledged)
                            {
                                if (!operation)
                                {
                                    check(a.maintenance_status().has_value(), "acknowledged job start persists");
                                }
                                else if (operation == 1)
                                {
                                    check(a.maintenance_status()->paused, "acknowledged pause persists");
                                }
                                else
                                {
                                    check(!a.maintenance_status(), "acknowledged cancellation/completion persists");
                                }
                            }
                            ++scenarios;
                        }
                        auto a = reopen_maintenance(cut);
                        if (auto job = a->maintenance_status(); job && job->paused)
                        {
                            a->pause_maintenance(false);
                        }
                        finish_native_maintenance(*a);
                        a->scrub();
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " native scrub/rebalance lifecycle crash/member-loss scenarios\n";
}

struct pool_rig
{
    struct test_group
    {
        raid_config config;
        std::vector<std::shared_ptr<media_image>> metadata;
        std::vector<std::shared_ptr<zoned_media_image>> data;
        std::vector<std::shared_ptr<storage_device>> md;
        std::vector<std::shared_ptr<zoned_device>> zd;
    };

    std::vector<test_group> groups;
    std::shared_ptr<simulation_scheduler> scheduler;

    explicit pool_rig(const std::vector<raid_config>& configs, std::uint64_t capacity = 240, std::uint32_t sector = 512)
    {
        for (std::size_t g = 0; g < configs.size(); ++g)
        {
            test_group group;
            group.config = configs[g];
            for (std::uint32_t i = 0; i < configs[g].members; ++i)
            {
                auto id = "group-" + std::to_string(g) + "-member-" + std::to_string(i);
                group.metadata.push_back(std::make_shared<media_image>(id, checkpoint_store::media_size + 1024 * 1024));
                group.data.push_back(
                    std::make_shared<zoned_media_image>(id, physical_geometry{sector, 256, capacity, 0, 0}, 12)
                );
            }
            groups.push_back(std::move(group));
        }
        restart();
    }

    pool_rig(const pool_rig& source)
    {
        for (const auto& g : source.groups)
        {
            test_group copy;
            copy.config = g.config;
            for (const auto& m : g.metadata)
            {
                copy.metadata.push_back(std::make_shared<media_image>(*m));
            }
            for (const auto& m : g.data)
            {
                copy.data.push_back(std::make_shared<zoned_media_image>(*m));
            }
            groups.push_back(std::move(copy));
        }
        restart();
    }

    void restart(const std::set<std::string>& missing = {})
    {
        scheduler = std::make_shared<simulation_scheduler>();
        for (auto& g : groups)
        {
            g.md.clear();
            g.zd.clear();
            for (std::size_t i = 0; i < g.metadata.size(); ++i)
            {
                if (!missing.contains(g.metadata[i]->identity))
                {
                    g.md.push_back(std::make_shared<memory_device>(g.metadata[i], scheduler));
                    g.zd.push_back(std::make_shared<memory_zoned_device>(g.data[i], scheduler));
                }
            }
        }
    }

    std::shared_ptr<stripe_array> create(std::size_t g, bool paged_checksums = false)
    {
        auto& a = groups.at(g);
        return std::make_shared<stripe_array>(
            checkpoint_store::create(a.md, a.config, "pool-group-" + std::to_string(g)),
            a.zd,
            10,
            4096,
            paged_checksums
        );
    }

    std::shared_ptr<stripe_array> open(std::size_t g, bool repair = false, bool allow_writes = true)
    {
        auto& a = groups.at(g);
        auto store = checkpoint_store::assemble(a.md, allow_writes);
        if (repair && !store.healthy())
        {
            store.begin_repair();
            complete_maintenance(store);
        }
        return std::make_shared<stripe_array>(std::move(store), a.zd);
    }

    std::unique_ptr<storage_pool> pool(std::size_t count = 2, bool repair = false, bool allow_writes = true)
    {
        std::vector<std::shared_ptr<stripe_array>> arrays;
        for (std::size_t i = 0; i < count; ++i)
        {
            arrays.push_back(open(i, repair, allow_writes));
        }
        return std::make_unique<storage_pool>(std::move(arrays));
    }
};

void pool_block_open_budget()
{
    physical_geometry member{4096, 65536, 65536, 128, 0};
    lab::check_pool_zone_budget(member, 128, true, false);
    rejects([&] { lab::check_pool_zone_budget(member, 129, true, false); });
    rejects([&] { lab::check_pool_zone_budget(member, 128, false, false); });
    lab::check_pool_zone_budget(member, 129, true, true);
    member.max_active = 129;
    rejects([&] { lab::check_pool_zone_budget(member, 128, true, false); });
    member.max_active = 130;
    lab::check_pool_zone_budget(member, 128, true, false);
    pool_rig rig({{raid_layout::raid5, 4}}, 240, 4096);
    for (auto& media : rig.groups.front().metadata)
    {
        media->bytes.resize(checkpoint_store::media_size + 4 * 1024 * 1024);
    }
    rig.restart();
    for (auto& media : rig.groups.front().data)
    {
        media->geometry.max_open = 128;
    }
    auto group = rig.create(0, true);
    lab::check_pool_zone_budget(rig.groups.front().zd.front()->geometry(), group->report_zones().size(), true, false);
    std::shared_ptr<storage_pool> pool = storage_pool::create(group, "finite-raid5");
    pool->create_volume("fs", 4);
    byte_buffer data(128 * 1024, 57);
    {
        block_volume volume(pool, "fs", 64, true, true);
        unsigned reclaimed = 0;
        for (unsigned i = 0; i < 32; ++i)
        {
            while (!volume.try_write((i % 2) * 32, data))
            {
                reclaimed += volume.step_gc().reclaimed;
            }
        }
        volume.flush();
        check(reclaimed > 0, "four-member RAID5 with 128 open zones crosses a GC boundary");
    }
    pool.reset();
    group.reset();
    rig.restart();
    std::shared_ptr<storage_pool> reopened = rig.pool(1);
    block_volume recovered(reopened, "fs");
    check(recovered.read(0, 32) == data && recovered.read(32, 32) == data, "finite-zone pool recovers extents");
}

void physical_report_hot_paths()
{
    pool_rig rig({layouts[0], layouts[0]}, 240, 4096);
    auto counts = std::make_shared<native_io_counts>();
    for (auto& group : rig.groups)
    {
        for (auto& device : group.zd)
        {
            device = std::make_shared<counted_zoned_device>(device, counts);
        }
    }
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0, true), "report-budget");
    pool->create_volume("move", 1);
    pool->create_volume("steady", 4);
    block_volume volume(pool, "steady", 64, true, true);
    pool->add_group(rig.create(1, true));
    *counts = {};
    byte_buffer batch(128 * 1024, 83);
    unsigned reclaimed = 0;
    for (unsigned i = 0; i < 10; ++i)
    {
        while (!volume.try_write((i % 2) * 32, batch))
        {
            reclaimed += volume.step_gc().reclaimed;
        }
    }
    check(reclaimed > 0, "overwrite workload crosses a GC boundary");
    volume.flush();
    check(
        volume.read(0, 32) == batch && !counts->full_reports,
        "batched checkpointed overwrites including GC must not request a full physical report"
    );
    pool->append("move", 0, byte_buffer(8192, 67));
    check(pool->begin_balance(pool->sequence()), "populated extents start a balance campaign");
    unsigned steps = 0;
    while (pool->balance_status())
    {
        pool->step_balance(4096);
        check(++steps < 100 && !counts->full_reports, "balance quanta must not enumerate physical zones");
    }
    check(pool->read("move", 0, 2) == byte_buffer(8192, 67), "balance data oracle");
}

void finish_pool_move(storage_pool& pool)
{
    for (unsigned i = 0; i < 1000; ++i)
    {
        if (!pool.move_status() || pool.step_move(4096))
        {
            return;
        }
    }
    throw std::runtime_error("pool move did not terminate");
}

void native_pool_tests()
{
    for (auto config : layouts)
    {
        pool_rig rig({config, config, config});
        auto anchor = rig.create(0), second = rig.create(1), third = rig.create(2);
        auto pool = storage_pool::create(anchor, "multi-group");
        pool->create_volume("a", 2);
        auto original = pool->volumes().at("a");
        byte_buffer expected(9 * 512, 83);
        pool->append("a", 0, expected);
        pool->append("a", 1, byte_buffer(512, 89));
        pool->add_group(second);
        pool->grow_volume("a", 3);
        pool->create_volume("b", 2);
        auto extents = pool->volumes().at("a").extents;
        check(
            extents[0].group == original.extents[0].group && extents[0].zone == original.extents[0].zone
                && extents[1].group == original.extents[1].group && extents[1].zone == original.extents[1].zone,
            "adding a group and growing a volume preserve existing logical addresses"
        );
        check(
            std::any_of(extents.begin(), extents.end(), [](const auto& x) { return x.group == 1; }),
            "whole zones are allocated across groups"
        );
        pool->append("b", 0, byte_buffer(512, 97));
        auto before = pool->report_volume("a")[0];
        pool->begin_move("a", 0, pool->groups()[1].id);
        rejects([&] { pool->append("a", 0, byte_buffer(512)); });
        rejects([&] { pool->manage("a", 0, zone_op::reset); });
        pool->step_move(4096);
        pool->step_move(4096);
        pool->pause_move(true);
        auto sequence = pool->sequence();
        check(!pool->step_move() && pool->sequence() == sequence, "paused pool move retains reservation without work");
        pool->append("b", 0, byte_buffer(512, 101));
        pool.reset();
        anchor.reset();
        second.reset();
        third.reset();
        rig.restart();
        pool = rig.pool();
        check(pool->move_status()->paused, "pool move pause survives reassembly from HDD members");
        pool->pause_move(false);
        finish_pool_move(*pool);
        auto after = pool->report_volume("a")[0];
        check(
            after.generation == before.generation && after.wp == before.wp && after.state == before.state,
            "cross-group promotion preserves logical zone contract"
        );
        check(pool->read("a", 0, 9) == expected, "pool move preserves source contents");
        pool->manage("a", 0, zone_op::reset);
        check(
            pool->report_volume("a")[0].generation == before.generation + 1
                && pool->read("a", 0, 9) == byte_buffer(9 * 512),
            "reset after movement increments logical generation and hides old bytes"
        );
        expected.assign(11 * 512, 103);
        pool->append("a", 0, expected);
        pool->manage("a", 0, zone_op::finish);
        pool->begin_move("a", 0, pool->groups()[0].id);
        pool->step_move(4096);
        pool->cancel_move();
        check(
            !pool->move_status() && pool->read("a", 0, 11) == expected,
            "cancelled pool move retains authoritative source"
        );
        pool->begin_move("a", 0, pool->groups()[0].id);
        finish_pool_move(*pool);
        check(
            pool->report_volume("a")[0].state == zone_state::full && pool->read("a", 0, 11) == expected,
            "full-zone migration preserves valid bytes and finish state"
        );
        pool->add_group(rig.open(2));
        pool->grow_volume("b", 3);
        pool->scrub();
        check(
            pool->read("b", 0, 2) ==
                [&]
                {
                    byte_buffer b(512, 97);
                    b.insert(b.end(), 512, 101);
                    return b;
                }(),
            "unrelated zone accepts writes throughout migration"
        );
        pool.reset();
        rig.restart();
        // Fail independently in every group, including the catalog anchor.
        std::set<std::string> missing;
        for (const auto& g : rig.groups)
        {
            for (std::uint32_t i = 0; i < config.parity(); ++i)
            {
                missing.insert(g.metadata[i]->identity);
            }
        }
        rig.restart(missing);
        pool = rig.pool(3);
        check(
            pool->read("a", 0, 11) == expected && pool->volumes().at("a").uuid == original.uuid,
            "multi-group degraded assembly preserves data and volume identity"
        );
        rejects([&] { pool->create_volume("readonly", 1); });
        rejects([&] { pool->manage("a", 0, zone_op::reset); });
        pool.reset();
        rig.restart();
        // A read-only catalog fences writes even to a fully healthy data group.
        auto readonly_anchor =
            std::make_shared<stripe_array>(checkpoint_store::assemble(rig.groups[0].md, false), rig.groups[0].zd);
        pool = std::make_unique<storage_pool>(std::vector{readonly_anchor, rig.open(1), rig.open(2)});
        auto reports = pool->report_volume("a");
        check(pool->group_writable(1), "data group is independently writable during catalog fencing test");
        rejects([&] { pool->manage("a", 2, zone_op::reset); });
        rejects([&] { pool->write("a", reports[2].start, byte_buffer(512, 131)); });
        rejects([&] { pool->append("a", 2, byte_buffer(512, 131)); });
        check(pool->read("a", reports[2].start, 1) == byte_buffer(512), "read-only catalog fences every data mutation");
        pool.reset();
        readonly_anchor.reset();
        rig.restart();
        // An unavailable data group affects its extents, not the catalog or
        // independently mapped zones in another group.
        pool = std::make_unique<storage_pool>(std::vector{rig.open(0), rig.open(2)});
        check(
            pool->read("a", 0, 11) == expected,
            "unaffected pool extents remain readable when another group is unavailable"
        );
        rejects([&] { pool->read("a", pool->report_volume("a")[0].length * 2, 1); });
    }
    pool_rig mixed({{raid_layout::mirror, 2}, {raid_layout::raid5, 3}});
    auto p = storage_pool::create(mixed.create(0), "mixed");
    p->add_group(mixed.create(1));
    p->create_volume("mirror", 1);
    p->create_volume("parity", 2, p->groups()[1].id);
    p->append("mirror", 0, byte_buffer(512, 107));
    p->append("parity", 0, byte_buffer(512, 109));
    rejects([&] { p->begin_move("mirror", 0, p->groups()[1].id); });
    check(
        p->read("mirror", 0, 1) == byte_buffer(512, 107) && p->read("parity", 0, 1) == byte_buffer(512, 109),
        "pool supports distinct immutable per-volume protection policies"
    );
}

void pool_block_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            pool_rig rig({config, config}, sector == 512 ? 160 : 48, sector);
            std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "translated-pool");
            pool->add_group(rig.create(1));
            pool->create_volume("metadata", 5);
            pool->create_volume("data", 2);
            auto block = std::make_unique<block_volume>(pool, "metadata", 12);
            check(block->writable() && block->blocks() == 12, "pool block exposes writable translation");
            auto target = pool->groups()[1].id;
            rejects([&] { block_volume duplicate(pool, "metadata"); });
            rejects([&] { pool->write("metadata", 0, byte_buffer(sector)); });
            rejects([&] { pool->append("metadata", 1, byte_buffer(sector)); });
            rejects([&] { pool->manage("metadata", 0, zone_op::reset); });
            rejects([&] { pool->grow_volume("metadata", 1); });
            rejects([&] { pool->begin_move("metadata", 0, target); });
            auto data_lease = pool->acquire_volume("data");
            auto wrong = std::make_shared<int>(0);
            std::shared_ptr<void> forged(wrong, data_lease.get());
            rejects([&] { pool->append("data", 0, byte_buffer(sector), forged); });
            rejects([&] { pool->append("metadata", 0, byte_buffer(sector), data_lease); });
            rejects([&] { pool->grow_volume("data", 1); });
            std::vector<byte_buffer> oracle(12, byte_buffer(4096));
            std::exception_ptr first_error, second_error;
            std::thread writer(
                [&]
                {
                    try
                    {
                        for (unsigned i = 0; i < 140; ++i)
                        {
                            auto lba = i % 12;
                            oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(i + 11));
                            if (i % 7 == 0)
                            {
                                block->discard(lba, 1);
                                oracle[lba] = byte_buffer(4096);
                            }
                            else
                            {
                                block->write(lba, oracle[lba]);
                            }
                            if (i % 11 == 0)
                            {
                                block->gc();
                            }
                        }
                    }
                    catch (...)
                    {
                        first_error = std::current_exception();
                    }
                }
            );
            std::thread other(
                [&]
                {
                    try
                    {
                        for (unsigned i = 0; i < 16; ++i)
                        {
                            pool->append("data", 0, byte_buffer(sector, static_cast<std::uint8_t>(31 + i)), data_lease);
                        }
                    }
                    catch (...)
                    {
                        second_error = std::current_exception();
                    }
                }
            );
            writer.join();
            other.join();
            if (first_error)
            {
                std::rethrow_exception(first_error);
            }
            if (second_error)
            {
                std::rethrow_exception(second_error);
            }
            for (unsigned i = 0; i < 12; ++i)
            {
                check(
                    block->read(i, 1) == oracle[i],
                    "pool translation GC preserves independent latest-version oracle"
                );
            }
            for (unsigned i = 0; i < 16; ++i)
            {
                check(
                    pool->read("data", i, 1) == byte_buffer(sector, static_cast<std::uint8_t>(31 + i)),
                    "pool zoned writes proceed during translated GC"
                );
            }
            block->flush();
            block->scrub();
            block.reset();
            data_lease.reset();
            auto original = pool->volumes().at("metadata");
            for (auto zone : {0U, 4U})
            {
                auto group = pool->volumes().at("metadata").extents[zone].group;
                pool->begin_move("metadata", zone, pool->groups()[1 - group].id);
                rejects([&] { block_volume during_move(pool, "metadata"); });
                pool->step_move(4096);
                pool->pause_move(true);
                pool.reset();
                rig.restart();
                pool = rig.pool();
                rejects([&] { block_volume paused_move(pool, "metadata"); });
                pool->pause_move(false);
                finish_pool_move(*pool);
                block = std::make_unique<block_volume>(pool, "metadata");
                for (unsigned i = 0; i < 12; ++i)
                {
                    check(
                        block->read(i, 1) == oracle[i],
                        "pool block recovers after interrupted header/data zone migration"
                    );
                }
                block.reset();
            }
            check(
                pool->volumes().at("metadata").uuid == original.uuid,
                "translation migration preserves pool volume UUID"
            );
            pool.reset();
            std::vector<std::set<std::uint32_t>> losses;
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                if (config.parity() == 1)
                {
                    losses.push_back({a});
                }
                else
                {
                    for (std::uint32_t b = a + 1; b < config.members; ++b)
                    {
                        losses.push_back({a, b});
                    }
                }
            }
            for (const auto& first : losses)
            {
                for (const auto& second : losses)
                {
                    std::set<std::string> missing;
                    for (auto i : first)
                    {
                        missing.insert(rig.groups[0].metadata[i]->identity);
                    }
                    for (auto i : second)
                    {
                        missing.insert(rig.groups[1].metadata[i]->identity);
                    }
                    rig.restart(missing);
                    pool = rig.pool();
                    block = std::make_unique<block_volume>(pool, "metadata");
                    check(!block->writable(), "independently degraded pool block is read-only");
                    for (unsigned i = 0; i < 12; ++i)
                    {
                        check(
                            block->read(i, 1) == oracle[i],
                            "pool block survives every independent maximum-loss combination"
                        );
                    }
                    rejects([&] { block->write(0, byte_buffer(4096)); });
                    block.reset();
                    pool.reset();
                }
            }
            rig.restart();
            pool = rig.pool();
            block = std::make_unique<block_volume>(pool, "metadata");
            block->write(3, byte_buffer(4096, 211));
            check(
                block->read(3, 1) == byte_buffer(4096, 211),
                "pool translation resumes healthy writes after reassembly"
            );
        }
    }
}

void pool_block_faults(bool paged = false, bool paged_checksums = false, bool checkpointed = false, bool packed = false)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        pool_rig base({config, config}, 160);
        {
            std::shared_ptr<storage_pool> p = storage_pool::create(base.create(0, paged_checksums), "block-faults");
            p->add_group(base.create(1, paged_checksums));
            p->create_volume("metadata", 5);
            p->create_volume("other", 1);
            p->append("other", 0, byte_buffer(512, 99));
            block_volume b(p, "metadata", 12, paged, checkpointed, packed);
            b.write(0, byte_buffer(12 * 4096, 31));
            b.write(0, byte_buffer(4096, 37));
            b.discard(1, 1);
        }
        for (unsigned operation = 0; operation < 3; ++operation)
        {
            auto act = [&](block_volume& b)
            {
                if (!operation)
                {
                    check(b.gc(), "pool translation fixture needs GC");
                }
                else if (operation == 1)
                {
                    b.write(2, byte_buffer(4096, 41));
                }
                else
                {
                    b.discard(2, 1);
                }
            };
            pool_rig control(base);
            {
                std::shared_ptr<storage_pool> p = control.pool();
                block_volume b(p, "metadata");
                act(b);
            }
            auto events = control.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    pool_rig cut(base);
                    bool ack = false;
                    {
                        std::shared_ptr<storage_pool> p = cut.pool();
                        block_volume b(p, "metadata");
                        cut.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(b);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected pool translation I/O fault");
                        }
                        if (!ack)
                        {
                            rejects([&] { b.write(0, byte_buffer(4096)); });
                        }
                    }
                    for (bool loss : {false, true})
                    {
                        std::set<std::string> missing;
                        if (loss)
                        {
                            for (std::size_t g = 0; g < 2; ++g)
                            {
                                for (std::uint32_t j = 0; j < config.parity(); ++j)
                                {
                                    missing.insert(cut.groups[g].metadata[(point + g + j) % config.members]->identity);
                                }
                            }
                        }
                        cut.restart(missing);
                        std::shared_ptr<storage_pool> p = cut.pool(2, false, false);
                        block_volume b(p, "metadata");
                        if (checkpointed)
                        {
                            check(
                                b.recovery_stats().checkpointed && b.recovery_stats().records_read <= 32,
                                "pool fault recovery reads at most one append"
                            );
                        }
                        check(
                            b.read(0, 1) == byte_buffer(4096, 37) && b.read(1, 1) == byte_buffer(4096)
                                && b.read(3, 1) == byte_buffer(4096, 31),
                            "pool GC crash preserves versions and tombstones"
                        );
                        auto value = b.read(2, 1), newer = byte_buffer(4096, operation == 2 ? 0 : 41);
                        check(
                            value == byte_buffer(4096, 31) || (operation && value == newer),
                            "pool block crash yields old or new block"
                        );
                        if (ack && operation)
                        {
                            check(value == newer, "acknowledged pool block survives crash and independent losses");
                        }
                        check(
                            p->read("other", 0, 1) == byte_buffer(512, 99),
                            "pool block crash isolates another volume"
                        );
                        ++scenarios;
                    }
                    cut.restart();
                    std::shared_ptr<storage_pool> p = cut.pool(2, true);
                    block_volume b(p, "metadata");
                    for (unsigned n = 0; n < 4; ++n)
                    {
                        b.write(3, byte_buffer(4096, static_cast<std::uint8_t>(51 + n)));
                    }
                    check(
                        b.read(1, 1) == byte_buffer(4096) && b.read(3, 1) == byte_buffer(4096, 54),
                        "pool block resumes after interrupted GC"
                    );
                }
            }
        }
    }
    std::cout << "  " << scenarios << (paged ? " paged" : "")
              << " pool block write/discard/GC crash and independent-group-loss scenarios\n";
}

void pool_frontend_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            pool_rig rig({config, config}, 240, sector);
            auto pool = storage_pool::create(rig.create(0), "frontend");
            pool->add_group(rig.create(1));
            pool->create_volume("v", 4);
            auto factor = sector / 512;
            auto native = pool->report_volume("v");
            frontend_request r{opcode::report, "v", 0, 0, {}};
            auto zones = dispatch(*pool, r).zones;
            check(
                zones.size() == 4 && zones[1].start_sector == native[1].start * factor
                    && zones[0].capacity_sectors == native[0].capacity * factor,
                "pool frontend reports Linux sector units"
            );
            r = {opcode::append, "v", 0, factor, byte_buffer(sector, 31)};
            check(
                dispatch(*pool, r).append_sector == 0 && dispatch(*pool, r).append_sector == factor,
                "pool frontend returns append positions"
            );
            r = {opcode::read, "v", 0, 2 * factor, {}};
            check(dispatch(*pool, r).data == byte_buffer(2 * sector, 31), "pool frontend reads appended data");
            r = {opcode::write_zeroes, "v", 2 * factor, factor, {}};
            dispatch(*pool, r);
            r = {opcode::write, "v", zones[1].start_sector, factor, byte_buffer(sector, 37)};
            dispatch(*pool, r);
            r = {opcode::read, "v", zones[1].start_sector - factor, 2 * factor, {}};
            auto expected = byte_buffer(sector);
            expected.insert(expected.end(), sector, 37);
            check(
                dispatch(*pool, r).data == expected,
                "pool frontend reads across a group boundary and unwritable tail"
            );
            r = {opcode::append, "v", factor, factor, byte_buffer(sector)};
            rejects([&] { dispatch(*pool, r); });
            r = {opcode::write, "v", 3 * factor, factor, byte_buffer(sector - 1)};
            rejects([&] { dispatch(*pool, r); });
            r = {opcode::read, "missing", 0, factor, {}};
            rejects([&] { dispatch(*pool, r); });
            if (factor > 1)
            {
                r = {opcode::read, "v", 1, factor, {}};
                rejects([&] { dispatch(*pool, r); });
            }
            r = {opcode::discard, "v", 0, factor, {}};
            rejects([&] { dispatch(*pool, r); });
            r = {opcode::reset, "v", 0, factor, {}};
            rejects([&] { dispatch(*pool, r); });
            r.sectors = static_cast<std::uint32_t>(zones[0].length_sectors);
            dispatch(*pool, r);
            check(pool->read("v", 0, 3) == byte_buffer(3 * sector), "pool frontend reset hides old data");
            r.op = opcode::open;
            dispatch(*pool, r);
            r.op = opcode::close;
            dispatch(*pool, r);
            r.op = opcode::finish;
            dispatch(*pool, r);
            check(pool->report_volume("v")[0].state == zone_state::full, "pool frontend forwards zone management");
            r = {opcode::flush, "v", 0, 0, {}};
            dispatch(*pool, r);
            r = {opcode::report, "v", zones[1].start_sector + factor, 0, {}};
            check(
                dispatch(*pool, r).zones.front().start_sector == zones[1].start_sector,
                "pool report includes containing zone"
            );
            auto lease = pool->acquire_volume("v");
            r = {opcode::reset, "v", 0, static_cast<std::uint32_t>(zones[0].length_sectors), {}};
            rejects([&] { dispatch(*pool, r); });
            dispatch(*pool, r, lease);
            r = {opcode::append, "v", 0, factor, byte_buffer(sector, 43)};
            rejects([&] { dispatch(*pool, r); });
            check(dispatch(*pool, r, lease).append_sector == 0, "pool frontend conveys owning append capability");
            r = {opcode::write, "v", factor, factor, byte_buffer(sector, 47)};
            dispatch(*pool, r, lease);
            r = {opcode::write_zeroes, "v", 2 * factor, factor, {}};
            dispatch(*pool, r, lease);
            check(
                pool->read("v", 1, 1) == byte_buffer(sector, 47) && pool->read("v", 2, 1) == byte_buffer(sector),
                "leased pool frontend writes and zeroes preserve units"
            );
        }
    }
}

void full_zone_append_bounds()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector);
            for (auto& media : rig.media)
            {
                media = std::make_shared<zoned_media_image>(
                    media->data->identity,
                    physical_geometry{sector, 32, 32, 0, 0},
                    4
                );
            }
            rig.restart();
            stripe_array a(rig.metadata.create(), rig.devices, 2, 2 * sector);
            a.create_volume("both", 2);
            auto count = a.report_zones()[0].capacity;
            a.append(0, byte_buffer(static_cast<std::size_t>(count * sector), 17));
            rejects([&] { a.append(0, byte_buffer(sector, 19)); });
            rejects([&] { a.append_volume("both", 0, byte_buffer(sector, 19)); });
            auto lease = a.acquire_volume("both");
            rejects([&] { a.append_volume("both", 0, byte_buffer(sector, 19), lease); });
            check(
                a.read(a.report_zones()[1].start, 1) == byte_buffer(sector),
                "full-zone append never rolls into the next native zone"
            );
        }
    }
    for (auto config : layouts)
    {
        pool_rig rig({config}, 256);
        auto p = storage_pool::create(rig.create(0), "pool-full-zone");
        p->create_volume("v", 2);
        auto report = p->report_volume("v");
        p->append("v", 0, byte_buffer(static_cast<std::size_t>(report[0].capacity * 512), 23));
        rejects([&] { p->append("v", 0, byte_buffer(512, 29)); });
        check(
            p->read("v", report[1].start, 1) == byte_buffer(512),
            "full-zone append never changes the next pool extent"
        );
    }
}

void native_pool_faults(bool live = false)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (unsigned operation = 0; operation < 7; ++operation)
        {
            if (live && operation != 1 && operation != 3)
            {
                continue;
            }
            pool_rig base({config, config, config});
            byte_buffer expected(9 * 512, 113);
            std::string uuid;
            {
                auto a = base.create(0, live), b = base.create(1, live);
                (void)base.create(2, live);
                auto p = storage_pool::create(a, "pool-faults");
                p->add_group(b);
                p->create_volume("v", 4);
                uuid = p->volumes().at("v").uuid;
                p->append("v", 0, expected);
                p->append("v", 1, byte_buffer(512, 127));
                if (operation >= 4)
                {
                    p->begin_move("v", 0, p->groups()[1].id);
                }
            }
            auto act = [&](pool_rig& rig, storage_pool& p)
            {
                auto lease = live ? p.acquire_volume("v") : std::shared_ptr<void>{};
                if (operation == 0)
                {
                    p.create_volume("extra", 1);
                }
                else if (operation == 1)
                {
                    p.grow_volume("v", 1, lease);
                }
                else if (operation == 2)
                {
                    p.add_group(rig.open(2));
                }
                else if (operation == 3)
                {
                    p.begin_move("v", 0, p.groups()[1].id, lease, live);
                }
                else if (operation == 4)
                {
                    finish_pool_move(p);
                }
                else if (operation == 5)
                {
                    p.pause_move(true);
                }
                else
                {
                    p.cancel_move();
                }
            };
            pool_rig control(base);
            {
                auto p = control.pool();
                act(control, *p);
            }
            auto events = control.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    pool_rig cut(base);
                    bool ack = false;
                    {
                        auto p = cut.pool();
                        cut.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(cut, *p);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected pool transaction I/O fault");
                        }
                    }
                    // Independently lose a maximum-budget set in both committed groups.
                    // Rotate identities by fault point to cover every member as well as
                    // the healthy assembly. The separate-process file integration test
                    // checks the exhaustive independent maximum-loss combinations.
                    for (bool loss : {false, true})
                    {
                        std::set<std::string> missing;
                        if (loss)
                        {
                            for (std::size_t g = 0; g < 2; ++g)
                            {
                                for (std::uint32_t j = 0; j < config.parity(); ++j)
                                {
                                    missing.insert(cut.groups[g].metadata[(point + g + j) % config.members]->identity);
                                }
                            }
                        }
                        cut.restart(missing);
                        auto p = cut.pool();
                        auto v = p->volumes().at("v");
                        check(
                            v.uuid == uuid && p->read("v", 0, 9) == expected,
                            "pool crash/loss preserves volume UUID and acknowledged data"
                        );
                        check(
                            p->read("v", p->groups()[0].zone_blocks, 1) == byte_buffer(512, 127),
                            "pool crash isolates another group's extent"
                        );
                        if (live && p->move_status())
                        {
                            check(p->move_status()->paused, "interrupted paused start never publishes a running job");
                        }
                        if (ack)
                        {
                            if (!operation)
                            {
                                check(p->volumes().contains("extra"), "acknowledged pool allocation persists");
                            }
                            else if (operation == 1)
                            {
                                check(v.extents.size() == 5, "acknowledged pool growth persists");
                            }
                            else if (operation == 2)
                            {
                                check(p->groups().size() == 3, "acknowledged group addition persists");
                            }
                            else if (operation == 3)
                            {
                                check(p->move_status().has_value(), "acknowledged migration reservation persists");
                            }
                            else if (operation == 4)
                            {
                                check(
                                    !p->move_status() && v.extents[0].group == 1,
                                    "acknowledged migration promotion persists"
                                );
                            }
                            else if (operation == 5)
                            {
                                check(
                                    p->move_status() && p->move_status()->paused,
                                    "acknowledged migration pause persists"
                                );
                            }
                            else
                            {
                                check(!p->move_status(), "acknowledged migration cancellation persists");
                            }
                        }
                        ++scenarios;
                    }
                    cut.restart();
                    auto p = cut.pool(2, true);
                    if (operation == 2)
                    {
                        p->add_group(cut.open(2, true));
                    }
                    if (p->move_status())
                    {
                        p->pause_move(false);
                        finish_pool_move(*p);
                    }
                    check(
                        p->read("v", 0, 9) == expected,
                        "pool resumes after interrupted catalog publication or copying"
                    );
                    p->scrub();
                }
            }
        }
    }
    std::cout << "  " << scenarios
              << " multi-group catalog/allocation/migration crash and independent-group-loss scenarios\n";
}

void native_pool_format_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        pool_rig base({config});
        {
            auto a = base.create(0);
        }
        pool_rig control(base);
        {
            auto p = storage_pool::create(control.open(0), "format-resume");
        }
        auto events = control.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= events; ++point)
            {
                pool_rig cut(base);
                {
                    auto a = cut.open(0);
                    cut.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        auto p = storage_pool::create(a, "format-resume");
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected pool format fault");
                    }
                }
                cut.restart();
                auto a = cut.open(0, true);
                auto p = storage_pool::create(a, "format-resume");
                p->create_volume("v", 1);
                p->append("v", 0, byte_buffer(512, 131));
                p->scrub();
                check(
                    p->read("v", 0, 1) == byte_buffer(512, 131),
                    "interrupted protected pool format resumes without host-side state"
                );
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " resumable pool format fault scenarios\n";
}

void shared_native_volume_tests()
{
    for (auto config : layouts)
    {
        native_rig rig(config, 512, 10);
        for (auto& media : rig.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 32, 28, 4, 8}, 10);
        }
        rig.restart();
        auto array = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 9, 1024);
        array->create_volume("metadata", 6);
        array->create_volume("data", 2);
        auto block = std::make_unique<block_volume>(array, "metadata", 6);
        block->write(0, byte_buffer(4096, 19));
        rejects([&] { block_volume duplicate(array, "metadata"); });
        rejects([&] { array->acquire_volume("metadata"); });
        rejects([&] { array->manage_volume("metadata", 0, zone_op::reset); });
        rejects([&] { array->append_volume("metadata", 1, byte_buffer(512)); });
        rejects([&] { array->write_volume("metadata", 0, byte_buffer(512)); });
        rejects([&] { array->manage(0, zone_op::reset); });
        rejects([&] { array->append(1, byte_buffer(512)); });
        rejects([&] { array->write(0, byte_buffer(512)); });
        rejects([&] { array->grow_volume("metadata", 1); });
        check(block->read(0, 1) == byte_buffer(4096, 19), "raw mutators cannot bypass a live translated-volume lease");
        auto lease = array->acquire_volume("data");
        rejects([&] { array->acquire_volume("data"); });
        rejects([&] { array->append_volume("data", 0, byte_buffer(512)); });
        auto wrong = std::make_shared<int>(0);
        rejects([&] { array->append_volume("data", 0, byte_buffer(512), wrong); });
        std::shared_ptr<void> alias(wrong, lease.get());
        rejects([&] { array->append_volume("data", 0, byte_buffer(512), alias); });
        rejects([&] { array->manage_volume("metadata", 0, zone_op::reset, lease); });
        rejects([&] { array->grow_volume("data", 1); });
        frontend_request request{opcode::append, "data", 0, 1, byte_buffer(512, 23)};
        rejects([&] { dispatch(*array, request); });
        check(dispatch(*array, request, lease).append_sector == 0, "native dispatch conveys the volume capability");
        array->manage_volume("data", 0, zone_op::reset, lease);
        std::exception_ptr block_error, native_error;
        std::thread block_writer(
            [&]
            {
                try
                {
                    for (unsigned i = 0; i < 48; ++i)
                    {
                        block->write(i % 6, byte_buffer(4096, static_cast<std::uint8_t>(31 + i)));
                    }
                }
                catch (...)
                {
                    block_error = std::current_exception();
                }
            }
        );
        std::thread native_writer(
            [&]
            {
                try
                {
                    for (unsigned i = 0; i < 16; ++i)
                    {
                        array->append_volume("data", 0, byte_buffer(512, static_cast<std::uint8_t>(91 + i)), lease);
                    }
                }
                catch (...)
                {
                    native_error = std::current_exception();
                }
            }
        );
        block_writer.join();
        native_writer.join();
        if (block_error)
        {
            std::rethrow_exception(block_error);
        }
        if (native_error)
        {
            std::rethrow_exception(native_error);
        }
        byte_buffer expected;
        for (unsigned i = 0; i < 16; ++i)
        {
            expected.insert(expected.end(), 512, static_cast<std::uint8_t>(91 + i));
        }
        check(
            array->read_volume("data", 0, 16) == expected,
            "concurrent native appends survive translated metadata GC"
        );
        for (unsigned i = 0; i < 6; ++i)
        {
            check(
                block->read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(73 + i)),
                "concurrent translated writes retain latest versions"
            );
        }
        block->scrub();
        block.reset();
        block = std::make_unique<block_volume>(array, "metadata");
        for (unsigned i = 0; i < 6; ++i)
        {
            check(
                block->read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(73 + i)),
                "new translated view recovers after the prior lease is released"
            );
        }
        block.reset();
        lease.reset();
        array.reset();
        rig.restart();
        array = std::make_shared<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        block = std::make_unique<block_volume>(array, "metadata");
        check(
            array->read_volume("data", 0, 16) == expected,
            "shared-array restart preserves the separate native volume"
        );
        for (unsigned i = 0; i < 6; ++i)
        {
            check(
                block->read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(73 + i)),
                "shared-array restart recovers protected metadata records"
            );
        }
        block->scrub();
    }
}

struct cache_rig
{
    std::shared_ptr<media_image> media;
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::shared_ptr<memory_device> device;
    std::shared_ptr<record_cache> cache;

    explicit cache_rig(std::uint64_t slots = 1)
    {
        media = std::make_shared<media_image>("cache", record_cache::media_size(slots));
        device = std::make_shared<memory_device>(media, scheduler);
        cache = record_cache::create_empty(device, slots);
    }
};

void record_cache_tests()
{
    cache_rig rig;
    byte_buffer a(4096, 71), b(4096, 83);
    record_cache::cache_key key{"owner", "attachment", 3, 7, crc32c(a)};
    check(!rig.cache->get(key), "empty cache is a miss");
    rig.cache->put(key, a);
    check(rig.cache->get(key) == a, "cache reads optional pending copy");
    rejects([&] { record_cache::open(rig.device); });
    auto foreign = key;
    foreign.owner = "foreign";
    check(!rig.cache->get(foreign), "cache owner isolation");
    foreign = key;
    foreign.attachment = "previous";
    check(!rig.cache->get(foreign), "cache attachment isolation");
    foreign = key;
    ++foreign.version;
    check(!rig.cache->get(foreign), "cache version isolation");
    foreign = key;
    ++foreign.lba;
    check(!rig.cache->get(foreign), "cache LBA isolation");
    foreign = key;
    foreign.checksum = crc32c(b);
    rig.cache->put(foreign, b);
    check(!rig.cache->get(key), "self-consistent cache record cannot override trusted HDD checksum");
    rig.cache->put(key, a);
    rig.device->flush();
    rig.media->bytes[record_cache::header_size + record_cache::page_size + 7] ^= 1;
    check(!rig.cache->get(key) && rig.cache->stats().corrupt == 1, "cache payload corruption misses");
    rig.cache->put(key, a);
    rig.device->flush();
    rig.media->bytes[record_cache::header_size + 8] ^= 1;
    check(!rig.cache->get(key) && rig.cache->stats().corrupt == 2, "cache metadata corruption misses");
    rig.cache->put(key, a);
    rig.device->flush();
    rig.cache.reset();
    rig.media->bytes[0] ^= 1;
    rig.cache = record_cache::open(rig.device);
    check(rig.cache->get(key) == a, "one valid cache label permits opening disposable data");
    rig.cache.reset();
    rig.media->bytes[record_cache::page_size] ^= 1;
    rejects([&] { record_cache::open(rig.device); });
    auto prior = rig.media->bytes;
    rejects([&] { record_cache::create_empty(rig.device, 1); });
    check(rig.media->bytes == prior, "cache formatting refuses existing data without writes");
    std::fill(rig.media->bytes.begin(), rig.media->bytes.end(), 0);
    rig.media->bytes.back() = 1;
    rejects([&] { record_cache::create_empty(rig.device, 1); });
    rejects([] { record_cache::media_size(0); });
    rejects([] { record_cache::media_size(UINT64_MAX); });
    // Persist only a replacement header or payload, including torn prefixes.
    for (auto index : {0U, 1U})
    {
        for (auto prefix : {7U, 4096U})
        {
            cache_rig cut;
            cut.cache->put(key, a);
            cut.device->flush();
            auto next = key;
            ++next.version;
            next.checksum = crc32c(b);
            cut.cache->put(next, b);
            cut.device->persist_pending(index, prefix);
            cut.device->power_cut();
            auto old = cut.cache->get(key), now = cut.cache->get(next);
            check(!old || old == a, "reordered overwrite cannot corrupt prior cache hit");
            check(!now || now == b, "reordered overwrite cannot corrupt new cache hit");
        }
    }
    cache_rig offline;
    offline.cache->put(key, a);
    offline.media->online = false;
    check(!offline.cache->get(key) && !offline.cache->stats().enabled, "cache read error disables optional cache");
    offline.cache->put(key, a);
    cache_rig write_error;
    write_error.media->online = false;
    write_error.cache->put(key, a);
    check(!write_error.cache->stats().enabled, "cache write error disables optional cache");
    cache_rig shared(2);
    std::exception_ptr first, second;
    auto concurrent = [&](std::string owner, std::exception_ptr& error)
    {
        try
        {
            auto own = key;
            own.owner = owner;
            for (unsigned i = 0; i < 200; ++i)
            {
                ++own.version;
                shared.cache->put(own, a);
                auto got = shared.cache->get(own);
                require(!got || got == a, errc::corrupt, "shared cache value mismatch");
            }
        }
        catch (...)
        {
            error = std::current_exception();
        }
    };
    std::thread t1(concurrent, "a", std::ref(first)), t2(concurrent, "b", std::ref(second));
    t1.join();
    t2.join();
    check(!first && !second, "shared cache serializes replacement across concurrent owners");
}

void block_cache_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            cache_rig cache;
            auto block = std::make_unique<block_volume>(block_array(rig, true), "block", 4);
            block->set_cache(cache.cache);
            block->write(0, byte_buffer(4 * 4096, 17));
            check(block->read(0, 1) == byte_buffer(4096, 17), "prime cache after multi-record HDD seal");
            auto hits = cache.cache->stats().hits;
            // If either native data or CMR is consulted, these reads must fail.
            for (auto& m : rig.media)
            {
                m->data->online = false;
            }
            for (auto& m : rig.metadata.media)
            {
                m->online = false;
            }
            check(
                block->read(0, 1) == byte_buffer(4096, 17) && cache.cache->stats().hits == hits + 1,
                "cache hit bypasses HDD data reads"
            );
            rejects([&] { block->scrub(); });
            block->set_cache(cache.cache);
            rejects([&] { block->read(0, 1); });
            for (auto& m : rig.media)
            {
                m->data->online = true;
            }
            for (auto& m : rig.metadata.media)
            {
                m->online = true;
            }
            check(block->read(0, 1) == byte_buffer(4096, 17), "reattachment starts cold and refills from HDD");
            cache.device->flush();
            cache.media->bytes[record_cache::header_size + record_cache::page_size] ^= 1;
            check(
                block->read(0, 1) == byte_buffer(4096, 17) && cache.cache->stats().corrupt == 1,
                "corrupt cache falls back to verified HDD record"
            );
            std::vector<byte_buffer> oracle(4, byte_buffer(4096, 17));
            for (unsigned i = 0; i < 100; ++i)
            {
                auto lba = i % 4;
                if (i % 5 == 0)
                {
                    block->discard(lba, 1);
                    oracle[lba] = byte_buffer(4096);
                }
                else
                {
                    oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(i + 21));
                    block->write(lba, oracle[lba]);
                }
                if (i % 7 == 0)
                {
                    cache.device->power_cut();
                    block->gc();
                }
                for (unsigned n = 0; n < 4; ++n)
                {
                    check(
                        block->read(n, 1) == oracle[n],
                        "one-slot cache saturation and GC preserve independent oracle"
                    );
                }
            }
            cache.media->online = false;
            block->write(0, byte_buffer(4096, 211));
            oracle[0] = byte_buffer(4096, 211);
            block->flush();
            block->scrub();
            check(!cache.cache->stats().enabled, "cache loss does not fail HDD durable write/flush");
            block.reset();
            cache.cache.reset();
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                for (std::uint32_t b = a; b < config.members; ++b)
                {
                    if ((config.parity() == 1 && b != a) || (config.parity() == 2 && b == a))
                    {
                        continue;
                    }
                    rig.restart({a, b});
                    block_volume recovered(block_array(rig), "block");
                    for (unsigned n = 0; n < 4; ++n)
                    {
                        check(
                            recovered.read(n, 1) == oracle[n],
                            "cache-free recovery survives every maximum HDD member loss"
                        );
                    }
                }
            }
        }
    }
    for (auto config : layouts)
    {
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t event = 0; event <= 2; ++event)
            {
                native_rig rig(config, 512, 6);
                cache_rig cache;
                bool ack = false;
                {
                    block_volume block(block_array(rig, true), "block", 4);
                    block.set_cache(cache.cache);
                    cache.scheduler->plan = fault_plan{cache.scheduler->events + event, fault, 511};
                    try
                    {
                        block.write(0, byte_buffer(4096, 229));
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    if (fault == fault_kind::io_error)
                    {
                        check(ack && block.writable(), "optional cache I/O error cannot poison durable block write");
                    }
                }
                rig.restart(config.parity() == 2 ? std::set<std::uint32_t>{0, 1} : std::set<std::uint32_t>{0});
                block_volume recovered(block_array(rig), "block");
                check(
                    recovered.read(0, 1) == byte_buffer(4096, 229),
                    "every cache mutation occurs after durable HDD append even if unacknowledged"
                );
            }
        }
    }
    for (auto config : layouts)
    {
        pool_rig rig({config, config});
        cache_rig cache;
        std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "cached-pool");
        pool->add_group(rig.create(1));
        pool->create_volume("a", 4);
        pool->create_volume("b", 4, pool->groups()[1].id);
        auto a = std::make_unique<block_volume>(pool, "a", 4), b = std::make_unique<block_volume>(pool, "b", 4);
        a->set_cache(cache.cache);
        b->set_cache(cache.cache);
        for (unsigned i = 0; i < 50; ++i)
        {
            a->write(0, byte_buffer(4096, static_cast<std::uint8_t>(i + 1)));
            b->write(0, byte_buffer(4096, static_cast<std::uint8_t>(i + 101)));
            check(
                a->read(0, 1) == byte_buffer(4096, i + 1) && b->read(0, 1) == byte_buffer(4096, i + 101),
                "shared pool cache isolates same LBA and version across volumes"
            );
            if (i % 3 == 0)
            {
                cache.device->power_cut();
                a->gc();
                b->gc();
            }
        }
        a->discard(0, 1);
        cache.media->online = false;
        b->write(1, byte_buffer(4096, 251));
        a.reset();
        b.reset();
        pool.reset();
        rig.restart();
        pool = rig.pool();
        block_volume ra(pool, "a"), rb(pool, "b");
        check(
            ra.read(0, 1) == byte_buffer(4096) && rb.read(0, 1) == byte_buffer(4096, 150)
                && rb.read(1, 1) == byte_buffer(4096, 251),
            "pool HDD-only recovery retains cache-loss writes and tombstones"
        );
        ra.scrub();
        rb.scrub();
    }
}

void deferred_io_tests()
{
    {
        lab::read_workers workers(2);
        for (unsigned generation = 1; generation <= 3; ++generation)
        {
            std::atomic<unsigned> completed = 0;
            std::vector<lab::read_workers::read_function> reads;
            for (unsigned tag = 0; tag < 8; ++tag)
            {
                reads.push_back(
                    [&, tag]
                    {
                        ++completed;
                        if (tag == 2)
                        {
                            throw error(errc::io, "injected record failure");
                        }
                        return byte_buffer(1, static_cast<std::uint8_t>(generation + tag));
                    }
                );
            }
            auto results = workers.run(reads);
            check(completed == 8 && results[2].error, "queue waits for all reads after one tag fails");
            for (unsigned tag = 0; tag < 8; ++tag)
            {
                if (tag != 2)
                {
                    check(
                        !results[tag].error && results[tag].bytes == byte_buffer(1, generation + tag),
                        "reused reader returns each generation to its original tag"
                    );
                }
            }
        }
    }
    {
        constexpr unsigned depth = 32;
        lab::read_workers workers(depth);
        std::vector<lab::read_workers::read_function> reads;
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            reads.push_back([tag] { return byte_buffer(1, static_cast<std::uint8_t>(tag)); });
        }
        auto result = workers.run(reads);
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            check(
                !result[tag].error && result[tag].bytes == byte_buffer(1, static_cast<std::uint8_t>(tag)),
                "a 32-tag direct-read batch preserves every result slot"
            );
        }
    }
    using namespace tau::shora::lab;
    ublksrv_io_desc io[5]{};
    io[0].op_flags = UBLK_IO_OP_WRITE;
    io[0].start_sector = 8;
    io[0].nr_sectors = 8;
    io[1].op_flags = UBLK_IO_OP_READ;
    io[1].start_sector = 128;
    io[1].nr_sectors = 8;
    io[2].op_flags = UBLK_IO_OP_READ;
    io[2].start_sector = 12;
    io[2].nr_sectors = 8;
    io[3].op_flags = UBLK_IO_OP_FLUSH;
    io[4].op_flags = UBLK_IO_OP_WRITE;
    io[4].start_sector = 256;
    io[4].nr_sectors = 8;
    std::vector<unsigned> pending{0, 1, 2, 3, 4}, completed;
    bool stopped = false, release = false;
    byte_buffer value(4096, 17);
    auto stop = [&] { return stopped; };
    auto ready = [](const auto&) { return true; };
    auto conflicts = block_conflicts;
    auto execute = [&](unsigned tag, const auto&)
    {
        if (tag == 0)
        {
            if (!release)
            {
                return completion{deferred_io, 0};
            }
            value.assign(4096, 29);
        }
        if (tag == 2)
        {
            check(value == byte_buffer(4096, 29), "overlapping read cannot overtake deferred write");
        }
        if (tag == 3)
        {
            check(!completed.empty() && completed.back() == 2, "flush waits for all earlier retained requests");
        }
        return completion{0, 0};
    };
    auto complete = [&](unsigned tag, const auto&, const auto& out)
    {
        check(out.result == (stopped ? -EIO : 0), "only final results reach Linux completion callback");
        completed.push_back(tag);
    };
    check(
        drain_pending(pending, io, stop, ready, conflicts, execute, complete),
        "disjoint read progresses during write deferral"
    );
    check(
        completed == std::vector<unsigned>{1} && pending == std::vector<unsigned>({0, 2, 3, 4}),
        "conflicting read and flush retain request ownership"
    );
    check(
        !drain_pending(pending, io, stop, ready, conflicts, execute, complete),
        "blocked pass does not spuriously complete requests"
    );
    release = true;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete);
    check(
        pending.empty() && completed == std::vector<unsigned>({1, 0, 2, 3, 4}),
        "retry restores conflict and flush ordering"
    );
    pending = {0, 4, 1};
    completed.clear();
    release = false;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete);
    check(
        completed == std::vector<unsigned>{1} && pending == std::vector<unsigned>({0, 4}),
        "small disjoint writes cannot starve an earlier GC reservation while disjoint reads progress"
    );
    pending = {0, 1, 2, 3, 4};
    completed.clear();
    release = false;
    stopped = true;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete);
    check(pending.empty() && completed.size() == 5, "shutdown fails every owned request without waiting for GC");
}

void incremental_gc_tests()
{
    std::size_t total_restarts = 0;
    for (auto config : layouts)
    {
        native_rig rig(config, 512, 6);
        for (auto& m : rig.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{512, 8192, 8192, 0, 0}, 6);
        }
        rig.restart();
        auto counts = std::make_shared<native_io_counts>();
        for (auto& d : rig.devices)
        {
            d = std::make_shared<counted_zoned_device>(d, counts);
        }
        auto a = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 5, 4096);
        a->create_volume("block", 5);
        block_volume b(a, "block", 1024);
        b.write(900, byte_buffer(4096, 41));
        b.write(901, byte_buffer(4096, 43));
        b.write(900, byte_buffer(4096, 47));
        rejects([&] { b.step_gc(0, 1); });
        rejects([&] { b.step_gc(4097, 1); });
        rejects([&] { b.step_gc(1, 0); });
        rejects([&] { b.step_gc(1, 33); });
        check(b.writable() && !b.step_gc().active, "idle and invalid GC steps preserve writable volume");
        check(b.start_gc(), "sparse GC fixture contains stale records");
        auto before = b.gc_status();
        check(before && before->live == 2, "live counters identify victim without map scan");
        *counts = {};
        auto step = b.step_gc(7, 1);
        check(step.scanned == 7 && !step.copied && b.gc_status()->cursor == 7, "GC obeys sparse map scan budget");
        check(!counts->read && !counts->written, "empty map scan performs no native data I/O");
        check(b.try_write(2, byte_buffer(4096, 49)), "foreground uses space outside active victim and copy reserve");
        std::size_t steps = 0;
        while (b.gc_status()->cursor <= 900)
        {
            auto status = b.gc_status();
            *counts = {};
            step = b.step_gc(7, 1);
            check(
                step.scanned <= 7 && step.copied <= 1 && step.finished <= 1,
                "GC quantum respects scan/copy/finish budgets"
            );
            check(
                counts->read + counts->written <= std::size_t(config.members) * 4 * 4096,
                "healthy GC native data traffic fits one-record stripe bound"
            );
            check(
                b.gc_status()->cursor - status->cursor == step.scanned,
                "reported scan work matches cursor advancement"
            );
            if (!step.copied)
            {
                check(!counts->read && !counts->written, "sparse scan never rereads data prefix");
            }
            check(++steps < 200, "sparse GC scan progresses");
        }
        check(b.gc_status()->live == 1, "copy decrements source live count");
        b.cancel_gc();
        check(
            !b.gc_status() && b.read(900, 1) == byte_buffer(4096, 47),
            "cancelling a partial copy retains its durable version"
        );
        check(b.start_gc() && b.gc_status()->cursor == 0, "cancelled GC reconstructs a victim with a fresh scan");
        b.write(900, byte_buffer(4096, 51));
        b.discard(901, 1);
        *counts = {};
        step = b.step_gc(7, 1);
        check(
            step.reclaimed && !step.active && !step.scanned && !step.copied,
            "zero-live victim resets in a separate quantum"
        );
        check(!counts->read && !counts->written, "retirement performs no data copy");
        check(
            b.read(2, 1) == byte_buffer(4096, 49) && b.read(900, 1) == byte_buffer(4096, 51)
                && b.read(901, 1) == byte_buffer(4096),
            "interleaved overwrite and tombstone cannot be resurrected by GC"
        );
        b.scrub();
    }
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            auto a = block_array(rig, true);
            auto count =
                static_cast<std::uint32_t>(3 * (a->report_volume("block")[0].capacity / (1 + 4096 / sector)) / 2);
            auto b = std::make_unique<block_volume>(std::move(a), "block", count);
            std::vector<byte_buffer> oracle(count, byte_buffer(4096));
            std::size_t deferred = 0, restarts = 0, cancels = 0;
            for (unsigned operation = 0; operation < 160; ++operation)
            {
                auto lba = (operation * 5 + operation / 7) % count;
                byte_buffer value(4096, static_cast<std::uint8_t>(operation + 17));
                unsigned retries = 0;
                bool restarted = false;
                for (;;)
                {
                    auto previous = b->read(lba, 1);
                    bool done = operation % 5 ? b->try_write(lba, value) : b->try_discard(lba, 1);
                    if (done)
                    {
                        oracle[lba] = operation % 5 ? value : byte_buffer(4096);
                        break;
                    }
                    ++deferred;
                    check(b->read(lba, 1) == previous, "deferred mutation has no partial user data effect");
                    auto progress = b->step_gc(2, 1);
                    check(
                        progress.scanned <= 2 && progress.copied <= 1,
                        "pressure relief performs one bounded GC quantum"
                    );
                    if (progress.copied && operation % 3 == 0 && !restarted)
                    {
                        b.reset();
                        rig.restart();
                        b = std::make_unique<block_volume>(block_array(rig), "block");
                        ++restarts;
                        restarted = true;
                    }
                    check(++retries < 1000, "deferred write eventually obtains safe reserve");
                }
                if (b->gc_status() && operation % 3 == 0)
                {
                    b.reset();
                    rig.restart();
                    b = std::make_unique<block_volume>(block_array(rig), "block");
                    ++restarts;
                    check(!b->gc_status(), "restart reconstructs data authority independently of volatile GC cursor");
                }
                else if (b->gc_status() && operation % 7 == 0)
                {
                    b->cancel_gc();
                    ++cancels;
                }
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    check(b->read(i, 1) == oracle[i], "pressure/restart/cancel retains independent logical oracle");
                }
            }
            check(deferred > 0, "pressure fixture must defer foreground writes");
            // Larger segments permit foreground progress before GC completes, which
            // deliberately abandons a cursor while its last empty zone is in use.
            total_restarts += restarts;
            std::cout << "  GC pressure sector=" << sector << " members=" << config.members << " deferrals=" << deferred
                      << " restarts=" << restarts << " cancels=" << cancels << '\n';
            b->flush();
            b->scrub();
            b.reset();
            for (std::uint32_t x = 0; x < config.members; ++x)
            {
                for (std::uint32_t y = x; y < config.members; ++y)
                {
                    if ((config.parity() == 1 && x != y) || (config.parity() == 2 && x == y))
                    {
                        continue;
                    }
                    rig.restart({x, y});
                    block_volume recovered(block_array(rig), "block");
                    for (std::uint32_t i = 0; i < count; ++i)
                    {
                        check(
                            recovered.read(i, 1) == oracle[i],
                            "incremental GC recovery survives maximum member loss"
                        );
                    }
                }
            }
        }
    }
    check(total_restarts > 0, "pressure matrix must reconstruct interrupted GC copy reserves");
    pool_rig rig({layouts[2], layouts[2]});
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "gc-concurrent");
    pool->add_group(rig.create(1));
    pool->create_volume("block", 5);
    block_volume b(pool, "block", 12);
    std::atomic<bool> stop = false;
    std::exception_ptr writer_error, gc_error;
    std::thread writer(
        [&]
        {
            try
            {
                for (unsigned i = 0; i < 150; ++i)
                {
                    b.write(i % 12, byte_buffer(4096, static_cast<std::uint8_t>(i + 1)));
                }
            }
            catch (...)
            {
                writer_error = std::current_exception();
            }
            stop = true;
        }
    );
    std::thread gc(
        [&]
        {
            try
            {
                while (!stop)
                {
                    if (b.start_gc())
                    {
                        auto step = b.step_gc(3, 1);
                        require(step.scanned <= 3 && step.copied <= 1, errc::bounds, "GC work budget exceeded");
                    }
                    else
                    {
                        std::this_thread::yield();
                    }
                }
            }
            catch (...)
            {
                gc_error = std::current_exception();
            }
        }
    );
    writer.join();
    gc.join();
    if (writer_error)
    {
        std::rethrow_exception(writer_error);
    }
    if (gc_error)
    {
        std::rethrow_exception(gc_error);
    }
    for (unsigned i = 0; i < 12; ++i)
    {
        check(
            b.read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>((i < 6 ? 144 : 132) + i + 1)),
            "concurrent foreground and GC keep latest versions"
        );
    }
    b.scrub();
}

void physical_block_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            auto array = block_array(rig, true);
            auto count =
                static_cast<std::uint32_t>(3 * (array->report_volume("block")[0].capacity / (1 + 4096 / sector)) / 2);
            std::vector<byte_buffer> oracle(count, byte_buffer(4096));
            auto block = std::make_unique<block_volume>(std::move(array), "block", count);
            check(
                block->blocks() == count && block->read(0, 1) == byte_buffer(4096),
                "fresh translated blocks read zero"
            );
            rejects([&] { block->write(0, byte_buffer(512)); });
            rejects([&] { block->read(count, 1); });
            // Fill every admitted block, then churn at maximum logical occupancy.
            for (std::uint32_t i = 0; i < count; ++i)
            {
                oracle[i] = byte_buffer(4096, 101);
                block->write(i, oracle[i]);
            }
            std::mt19937 rng(9182);
            for (unsigned step = 0; step < 90; ++step)
            {
                auto lba = rng() % count;
                if (step % 5 == 0)
                {
                    block->discard(lba, 1);
                    oracle[lba] = byte_buffer(4096);
                }
                else
                {
                    oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(step));
                    block->write(lba, oracle[lba]);
                }
                if (step % 9 == 0)
                {
                    block->gc();
                }
                if (step % 13 == 0)
                {
                    block.reset();
                    rig.restart();
                    block = std::make_unique<block_volume>(block_array(rig), "block");
                }
                for (unsigned i = 0; i < count; ++i)
                {
                    check(block->read(i, 1) == oracle[i], "physical block overwrite/discard/GC independent oracle");
                }
            }
            block->flush();
            block->scrub();
            block.reset();
            for (std::uint32_t member = 0; member < config.members; ++member)
            {
                rig.restart({member});
                block_volume degraded(block_array(rig), "block");
                check(!degraded.writable(), "degraded block volume is read-only");
                for (unsigned i = 0; i < count; ++i)
                {
                    check(degraded.read(i, 1) == oracle[i], "HDD-only block reconstruction with member loss");
                }
                rejects([&] { degraded.write(0, byte_buffer(4096)); });
            }
        }
    }
}

void physical_block_faults(bool with_cache)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        {
            block_volume b(block_array(base, true), "block", 4);
            b.write(0, byte_buffer(4 * 4096, 31));
            b.write(0, byte_buffer(4096, 37));
            b.discard(1, 1);
        }
        for (unsigned operation = 0; operation < 3; ++operation)
        {
            auto act = [&](block_volume& b)
            {
                if (!operation)
                {
                    check(b.gc(), "fixture must need physical GC");
                }
                else if (operation == 1)
                {
                    b.write(2, byte_buffer(4096, 41));
                }
                else
                {
                    b.discard(2, 1);
                }
            };
            native_rig control(base);
            {
                cache_rig cache;
                block_volume b(block_array(control), "block");
                if (with_cache)
                {
                    b.set_cache(cache.cache);
                }
                act(b);
            }
            auto events = control.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_rig cut(base);
                    bool ack = false;
                    {
                        cache_rig cache;
                        block_volume b(block_array(cut), "block");
                        if (with_cache)
                        {
                            b.set_cache(cache.cache);
                            cache.media->online = point % 3 != 0;
                        }
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(b);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected injected translation I/O error");
                        }
                        if (!ack)
                        {
                            rejects([&] { b.write(0, byte_buffer(4096)); });
                        }
                    }
                    std::vector<std::set<std::uint32_t>> losses{{}};
                    for (std::uint32_t a = 0; a < config.members; ++a)
                    {
                        losses.push_back({a});
                        if (config.parity() == 2)
                        {
                            for (std::uint32_t c = a + 1; c < config.members; ++c)
                            {
                                losses.push_back({a, c});
                            }
                        }
                    }
                    for (const auto& missing : losses)
                    {
                        cut.restart(missing);
                        block_volume b(block_array(cut), "block");
                        check(
                            b.read(0, 1) == byte_buffer(4096, 37) && b.read(1, 1) == byte_buffer(4096)
                                && b.read(3, 1) == byte_buffer(4096, 31),
                            "GC crash preserves old writes and tombstones"
                        );
                        auto value = b.read(2, 1);
                        auto newer = byte_buffer(4096, operation == 2 ? 0 : 41);
                        check(
                            value == byte_buffer(4096, 31) || (operation && value == newer),
                            "translation crash exposes old or new block"
                        );
                        if (ack && operation)
                        {
                            check(value == newer, "acknowledged translated mutation survives member loss");
                        }
                        ++scenarios;
                    }
                    cut.restart();
                    auto store = checkpoint_store::assemble(cut.metadata.devices);
                    if (!store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    block_volume resumed(std::make_unique<stripe_array>(std::move(store), cut.devices), "block");
                    // Repeated GC after an interrupted copy must restore reserve
                    // without resurrecting a discarded older record.
                    for (unsigned n = 0; n < 8; ++n)
                    {
                        resumed.write(3, byte_buffer(4096, static_cast<std::uint8_t>(51 + n)));
                    }
                    check(
                        resumed.read(1, 1) == byte_buffer(4096) && resumed.read(3, 1) == byte_buffer(4096, 58),
                        "translation continues after interrupted GC"
                    );
                    resumed.scrub();
                }
            }
        }
    }
    std::cout << "  " << scenarios << " physical block overwrite/discard/GC crash/member-loss scenarios\n";
}

void native_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector);
            auto stripe = 2 * sector * config.data_members();
            {
                stripe_array array(rig.metadata.create(), rig.devices, 2, 2 * sector);
                check(array.append(0, byte_buffer(sector, 61)) == 0, "native small append");
                for (const auto& d : rig.devices)
                {
                    check(d->report_zones()[0].wp == 0, "partial native tail needs no physical stripe");
                }
                check(array.read(0, 1) == byte_buffer(sector, 61), "checkpoint-protected tail read");
                array.append(0, byte_buffer(stripe * 2 - sector, 63));
                array.append(0, byte_buffer(sector, 65));
                auto report = array.report_zones();
                check(report[0].wp == stripe * 2 / sector + 1, "sealed stripe and partial tail pointer");
                byte_buffer expected(stripe * 2 + sector, 63);
                std::fill_n(expected.begin(), sector, 61);
                std::fill(expected.end() - sector, expected.end(), 65);
                check(
                    array.read(0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "native stripes and tail form one range"
                );
                array.append(1, byte_buffer(sector, 71));
                array.manage(0, zone_op::finish);
                report = array.report_zones();
                check(report[0].wp == report[0].capacity, "native finish pointer");
                auto whole = array.read(0, static_cast<std::uint32_t>(report[0].length));
                expected.resize(whole.size());
                check(whole == expected, "native finish and capacity holes read zero");
                rejects([&] { array.append(0, byte_buffer(sector)); });
                array.flush();
                array.scrub();
                array.manage(0, zone_op::reset);
                array.append(0, byte_buffer(sector, 73));
                check(
                    array.read(0, 2) ==
                        [&]
                        {
                            byte_buffer b(2 * sector);
                            std::fill_n(b.begin(), sector, 73);
                            return b;
                        }(),
                    "reset generation hides old physical bytes"
                );
                check(array.read(report[1].start, 1) == byte_buffer(sector, 71), "native cross-zone reset isolation");
                array.manage(0, zone_op::close);
                array.manage(0, zone_op::open);
                rejects([&] { array.write(0, byte_buffer(sector)); });
            }
            rig.restart();
            stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            check(
                recovered.read(0, 1) == byte_buffer(sector, 73) && recovered.report_zones()[0].generation == 1,
                "native restart generation/data"
            );
            recovered.append(0, byte_buffer(stripe, 79));
            recovered.scrub();
            for (std::uint32_t missing = 0; missing < config.members; ++missing)
            {
                native_rig cut(rig);
                cut.restart({missing});
                stripe_array degraded(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                check(
                    degraded.read(0, 1) == byte_buffer(sector, 73)
                        && degraded.read(1, stripe / sector) == byte_buffer(stripe, 79),
                    "native degraded stripe/tail recovery"
                );
                check(!degraded.writable(), "native degraded assembly is read-only");
            }
            // Corruption is an erasure for reads, but scrub must report lost protection.
            auto reports = rig.devices[0]->report_zones();
            std::size_t band = 0;
            while (band < reports.size() && reports[band].wp == 0)
            {
                ++band;
            }
            check(band < reports.size(), "native corruption fixture has a sealed band");
            rig.media[0]->data->bytes[band * 32 * sector] ^= 1;
            check(recovered.read(0, 1) == byte_buffer(sector, 73), "native checksum-directed reconstruction");
            rejects([&] { recovered.scrub(); });
            recovered.repair_zone(0);
            recovered.scrub();
            check(
                recovered.read(0, 1) == byte_buffer(sector, 73),
                "native repair republishes a fully verified physical band"
            );
        }
    }
}

void native_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (int operation = 0; operation < 5; ++operation)
        {
            native_rig base(config);
            auto stripe = 1024 * config.data_members();
            byte_buffer old(stripe + 512, 81), suffix(operation == 4 ? 3 * stripe : stripe, 83), updated = old;
            updated.insert(updated.end(), suffix.begin(), suffix.end());
            {
                stripe_array array(base.metadata.create(), base.devices, 2, 1024);
                array.append(0, old);
                array.append(1, byte_buffer(512, 89));
                if (operation == 2)
                {
                    updated.clear();
                }
                if (operation == 3)
                {
                    updated = old;
                    updated.resize(static_cast<std::size_t>(array.report_zones()[0].capacity * 512));
                }
            }
            base.restart();
            if (operation == 1)
            {
                // Simulate an uncommitted device command on only one mirror/stripe
                // member. The next logical append must copy to a fresh band.
                base.devices[0]->write(1024, byte_buffer(512, 91));
                base.devices[0]->flush();
                base.restart();
            }
            auto act = [&](stripe_array& array)
            {
                if (operation == 2)
                {
                    array.manage(0, zone_op::reset);
                }
                else if (operation == 3)
                {
                    array.manage(0, zone_op::finish);
                }
                else
                {
                    array.append(0, suffix);
                }
            };
            native_rig control(base);
            {
                stripe_array array(checkpoint_store::assemble(control.metadata.devices), control.devices);
                act(array);
            }
            auto events = control.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_rig cut(base);
                    bool acknowledged = false;
                    {
                        stripe_array array(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(array);
                            acknowledged = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected native injected I/O error");
                        }
                        if (!acknowledged)
                        {
                            rejects([&] { array.append(0, byte_buffer(512)); });
                        }
                    }
                    std::vector<std::set<std::uint32_t>> losses{{}};
                    for (std::uint32_t a = 0; a < config.members; ++a)
                    {
                        losses.push_back({a});
                        if (config.parity() == 2)
                        {
                            for (std::uint32_t b = a + 1; b < config.members; ++b)
                            {
                                losses.push_back({a, b});
                            }
                        }
                    }
                    for (const auto& missing : losses)
                    {
                        cut.restart(missing);
                        stripe_array recovered(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                        auto report = recovered.report_zones();
                        auto visible = report[0].wp * 512;
                        check(
                            visible == old.size() || visible == updated.size(),
                            "native crash publishes an atomic old/new range"
                        );
                        if (acknowledged)
                        {
                            check(visible == updated.size(), "acknowledged native append survives crash/member loss");
                        }
                        auto expected = visible == old.size() ? old : updated;
                        expected.resize(static_cast<std::size_t>(report[0].length * 512));
                        check(
                            recovered.read(0, static_cast<std::uint32_t>(report[0].length)) == expected,
                            "native independent logical oracle after crash/member loss"
                        );
                        check(
                            recovered.read(report[1].start, 1) == byte_buffer(512, 89),
                            "native failed append isolates other zones"
                        );
                        ++scenarios;
                    }
                    cut.restart();
                    auto store = checkpoint_store::assemble(cut.metadata.devices);
                    if (!store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    stripe_array writable(std::move(store), cut.devices);
                    if (writable.report_zones()[0].state == zone_state::full)
                    {
                        writable.manage(0, zone_op::reset);
                    }
                    auto before = writable.report_zones()[0].wp;
                    writable.append(0, byte_buffer(stripe, 97));
                    check(
                        writable.read(before, stripe / 512) == byte_buffer(stripe, 97),
                        "native recovery remaps divergent pointers before more writes"
                    );
                    writable.scrub();
                }
            }
        }
    }
    std::cout << "  " << scenarios << " native append/remap/reset/finish crash/member-loss scenarios\n";
}

void native_volume_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector);
            auto factor = sector / 512;
            {
                stripe_array array(rig.metadata.create(), rig.devices, 2, 2 * sector);
                array.create_volume("a", 1);
                array.create_volume("b", 1);
                rejects([&] { array.create_volume("a", 1); });
                rejects([&] { array.create_volume("c", 1); });
                auto result = dispatch(array, {opcode::append, "a", 0, factor, byte_buffer(sector, 101)});
                check(result.append_sector == 0, "native frontend append sector address");
                dispatch(array, {opcode::append, "b", 0, factor, byte_buffer(sector, 103)});
                array.grow_pool(1);
                array.grow_volume("a", 1);
                auto zones = dispatch(array, {opcode::report, "a", 0, 0, {}}).zones;
                check(
                    zones.size() == 2 && zones[1].start_sector == zones[0].length_sectors,
                    "native volume growth preserves contiguous exported address space"
                );
                array.manage_volume("a", 0, zone_op::close);
                auto stripe = 2 * sector * config.data_members();
                auto appended = dispatch(
                    array,
                    {opcode::append, "a", zones[1].start_sector, stripe / 512, byte_buffer(stripe, 107)}
                );
                check(appended.append_sector == zones[1].start_sector, "native noncontiguous extent append address");
                dispatch(array, {opcode::reset, "a", 0, static_cast<std::uint32_t>(zones[0].length_sectors), {}});
                check(
                    array.read_volume("a", 0, 1) == byte_buffer(sector)
                        && array.read_volume("b", 0, 1) == byte_buffer(sector, 103),
                    "native volume reset isolation"
                );
                check(
                    dispatch(array, {opcode::read, "a", zones[1].start_sector, stripe / 512, {}}).data
                        == byte_buffer(stripe, 107),
                    "native grown extent routing"
                );
                rejects([&] { dispatch(array, {opcode::discard, "a", 0, factor, {}}); });
                rejects([&] { array.write_volume("b", zones[0].length_sectors / factor, byte_buffer(sector)); });
                rejects([&] { array.grow_pool(1); });
            }
            rig.restart({0});
            stripe_array recovered(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            auto zones = recovered.report_volume("a");
            check(
                zones.size() == 2 && recovered.read_volume("a", zones[1].start, 1) == byte_buffer(sector, 107)
                    && recovered.read_volume("b", 0, 1) == byte_buffer(sector, 103),
                "native volume ownership/growth survives restart/member loss"
            );
        }
    }
    for (auto config : layouts)
    {
        native_rig base(config);
        {
            stripe_array a(base.metadata.create(), base.devices, 2, 1024);
            a.create_volume("a", 1);
            a.create_volume("b", 1);
            a.append_volume("a", 0, byte_buffer(512, 109));
            a.append_volume("b", 0, byte_buffer(512, 113));
            a.grow_pool(1);
        }
        native_rig control(base);
        {
            stripe_array a(checkpoint_store::assemble(control.metadata.devices), control.devices);
            a.grow_volume("a", 1);
        }
        auto events = control.metadata.scheduler->events;
        for (std::size_t point = 0; point <= events; ++point)
        {
            native_rig cut(base);
            bool ack = false;
            {
                stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                cut.metadata.scheduler->plan = fault_plan{point, fault_kind::crash_after, 0};
                try
                {
                    a.grow_volume("a", 1);
                    ack = true;
                }
                catch (const power_cut_event&)
                {
                }
            }
            cut.restart({0});
            stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
            auto zones = a.report_volume("a");
            check(zones.size() == 1 || zones.size() == 2, "native growth has atomic old/new ownership");
            if (ack)
            {
                check(zones.size() == 2, "acknowledged native growth survives member loss");
            }
            check(
                a.read_volume("a", 0, 1) == byte_buffer(512, 109) && a.read_volume("b", 0, 1) == byte_buffer(512, 113),
                "native growth preserves both volumes"
            );
            if (zones.size() == 2)
            {
                check(
                    a.read_volume("a", zones[1].start, 1) == byte_buffer(512),
                    "new native extent is zero-filled logically"
                );
            }
        }
    }
}

void native_tail_tests()
{
    for (auto config : layouts)
    {
        test_rig metadata(config, checkpoint_store::media_size + 4 * 1024 * 1024);
        std::vector<std::shared_ptr<zoned_media_image>> media;
        std::vector<std::shared_ptr<zoned_device>> devices;
        auto connect = [&]
        {
            devices.clear();
            for (const auto& m : media)
            {
                devices.push_back(std::make_shared<memory_zoned_device>(m, metadata.scheduler));
            }
        };
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            media.push_back(
                std::make_shared<zoned_media_image>(
                    "disk-" + std::to_string(i),
                    physical_geometry{512, 512, 512, 0, 0},
                    6
                )
            );
        }
        connect();
        const auto record_size = ((64 * 1024 * config.data_members() + 512 + 4095) / 4096) * 4096;
        const auto end_of_slot = checkpoint_store::media_size + 2 * record_size - 1;
        {
            stripe_array a(metadata.create(), devices, 5, 64 * 1024);
            // An older, longer frame may leave a suffix in the destination slot.
            for (const auto& m : metadata.media)
            {
                m->bytes[end_of_slot] = 77;
            }
            for (std::uint32_t i = 0; i < 5; ++i)
            {
                a.append(i, byte_buffer(48 * 1024, static_cast<std::uint8_t>(131 + i)));
            }
            for (const auto& m : metadata.media)
            {
                check(m->bytes[end_of_slot] == 77, "short tail leaves unused slot sectors untouched");
            }
            auto root = checkpoint_store::assemble(metadata.devices, false);
            check(
                root.payload().size() < 1024,
                "replicated tails larger than checkpoint capacity leave a bounded root"
            );
            a.scrub();
        }
        metadata.restart();
        connect();
        metadata.media[0]->bytes[checkpoint_store::media_size + record_size] ^= 1; // Zone 0, tail version 1.
        {
            stripe_array a(checkpoint_store::assemble(metadata.devices), devices);
            auto zones = a.report_zones();
            for (std::uint32_t i = 0; i < 5; ++i)
            {
                check(
                    a.read(zones[i].start, 96) == byte_buffer(48 * 1024, static_cast<std::uint8_t>(131 + i)),
                    "replicated tail recovery preserves each zone"
                );
            }
            rejects([&] { a.scrub(); });
            a.repair_zone(0);
            a.scrub();
        }
        for (const auto& m : metadata.media)
        {
            m->bytes[checkpoint_store::media_size] ^= 1; // Repaired version 2, active slot zero.
        }
        metadata.restart();
        connect();
        rejects([&] { stripe_array a(checkpoint_store::assemble(metadata.devices), devices); });
    }
}

void engine_tests()
{
    for (auto config : layouts)
    {
        test_rig rig(config);
        legacy_engine e(rig.create(), device_geometry{}, 8);
        e.create_volume("a", volume_mode::zoned, 2);
        e.create_volume("b", volume_mode::zoned, 1);
        e.create_volume("c", volume_mode::conventional, 2);
        check(e.append("a", 0, byte_buffer(512, 1)) == 0, "append address");
        e.write("a", 1, byte_buffer(512, 2));
        rejects([&] { e.write("a", 0, byte_buffer(512, 3)); });
        e.append("b", 0, byte_buffer(512, 4));
        e.manage("a", 0, zone_op::reset);
        check(e.read("a", 0, 1) == byte_buffer(512) && e.read("b", 0, 1) == byte_buffer(512, 4), "reset isolation");
        e.manage("a", 0, zone_op::open);
        e.manage("a", 0, zone_op::close);
        e.manage("a", 0, zone_op::finish);
        check(e.read("a", 0, 28) == byte_buffer(512 * 28), "finished unwritten ranges read zero");
        rejects([&] { e.append("a", 0, byte_buffer(512)); });
        e.manage("a", 0, zone_op::reset);
        e.write("a", 0, byte_buffer(512 * 28, 5));
        rejects([&] { e.write("a", 28, byte_buffer(512)); });
        check(e.read("a", 28, 4) == byte_buffer(512 * 4), "capacity hole zero reads");
        e.set_cache_capacity(2);
        e.write("c", 2, byte_buffer(512, 8));
        check(e.read("c", 2, 1) == byte_buffer(512, 8), "block write");
        e.write("c", 2, byte_buffer(512, 9));
        check(e.read("c", 2, 1) == byte_buffer(512, 9), "latest version cache invalidation");
        e.destage("c", 1);
        e.discard("c", 2, 1);
        check(e.read("c", 2, 1) == byte_buffer(512), "discard shadows destaged data");
        e.gc("c");
        e.destage("c", 1);
        e.write("c", 4, byte_buffer(512, 6));
        e.drop_cache();
        e.flush();
        e.grow_pool(2);
        e.grow_volume("b", 1);
        e.start_job(legacy_job_kind::rebalance, "a");
        check(!e.step_job(), "bounded job progress");
        e.pause_job(true);
        check(!e.step_job(), "paused job");
        rig.restart();
        legacy_engine recovered(checkpoint_store::assemble(rig.devices));
        check(recovered.state().job->progress == 1 && recovered.state().job->paused, "persistent job state");
        recovered.pause_job(false);
        check(recovered.step_job(), "resumed job completion");
        check(recovered.read("a", 0, 28) == byte_buffer(512 * 28, 5), "rebalance data preservation");
        check(
            recovered.read("c", 2, 1) == byte_buffer(512) && recovered.read("c", 4, 1) == byte_buffer(512, 6),
            "cache-free HDD recovery"
        );
        recovered.start_job(legacy_job_kind::scrub, "a");
        while (!recovered.step_job())
        {
        }
        recovered.start_job(legacy_job_kind::rebalance, "a");
        recovered.step_job();
        recovered.cancel_job();
        rejects([&] { recovered.step_job(); });
        rig.restart();
        legacy_engine after_cancel(checkpoint_store::assemble(rig.devices));
        check(
            !after_cancel.state().job && after_cancel.read("a", 0, 28) == byte_buffer(512 * 28, 5),
            "durable cancellation preserves completed moves"
        );
        rejects([&] { recovered.create_volume("too-large", volume_mode::zoned, 20); });
    }
    test_rig rig({raid_layout::mirror, 2});
    device_geometry g;
    g.max_open = 1;
    g.max_active = 1;
    legacy_engine e(rig.create(), g, 4);
    e.create_volume("v", volume_mode::zoned, 3);
    e.append("v", 0, byte_buffer(512));
    rejects([&] { e.manage("v", 1, zone_op::open); });
    e.manage("v", 0, zone_op::close);
    rejects([&] { e.manage("v", 1, zone_op::open); });
    e.manage("v", 0, zone_op::finish);
    e.manage("v", 1, zone_op::open);
}

void block_pressure()
{
    test_rig rig({raid_layout::raid5, 3});
    legacy_engine e(rig.create(), device_geometry{}, 6);
    e.create_volume("v", volume_mode::conventional, 4);
    for (std::uint32_t i = 0; i < legacy_engine::log_limit; ++i)
    {
        e.write("v", i, byte_buffer(512, static_cast<std::uint8_t>(i)));
    }
    rejects([&] { e.write("v", 33, byte_buffer(512)); });
    e.destage("v", 16);
    e.write("v", 33, byte_buffer(512, 7));
    e.write_zeroes("v", 3, 1);
    e.destage("v", 32);
    e.gc("v");
    check(
        e.read("v", 3, 1) == byte_buffer(512) && e.read("v", 33, 1) == byte_buffer(512, 7),
        "pressure/destage/zeroes"
    );
}

void engine_crashes()
{
    for (auto config : layouts)
    {
        test_rig base(config);
        {
            legacy_engine e(base.create(), device_geometry{}, 7);
            e.create_volume("z", volume_mode::zoned, 2);
            e.create_volume("b", volume_mode::conventional, 2);
            e.append("z", 0, byte_buffer(512, 42));
            e.write("b", 3, byte_buffer(512, 19));
        }
        std::vector<std::function<void(legacy_engine&)>> operations{
            [](legacy_engine& e) { e.manage("z", 0, zone_op::reset); },
            [](legacy_engine& e) { e.write("b", 3, byte_buffer(512, 23)); },
            [](legacy_engine& e) { e.destage("b", 1); },
            [](legacy_engine& e) { e.grow_volume("z", 1); },
            [](legacy_engine& e) { e.start_job(legacy_job_kind::rebalance, "z"); },
            [](legacy_engine& e)
            {
                e.start_job(legacy_job_kind::rebalance, "z");
                e.step_job();
            }
        };
        for (std::size_t operation = 0; operation < operations.size(); ++operation)
        {
            test_rig count(base);
            legacy_engine c(checkpoint_store::assemble(count.devices));
            operations[operation](c);
            auto events = count.scheduler->events;
            for (std::size_t point = 0; point <= events; ++point)
            {
                test_rig cut(base);
                legacy_engine e(checkpoint_store::assemble(cut.devices));
                cut.scheduler->plan = fault_plan{point, fault_kind::crash_after, 0};
                bool ack = false;
                try
                {
                    operations[operation](e);
                    ack = true;
                }
                catch (const power_cut_event&)
                {
                }
                cut.restart({0});
                legacy_engine r(checkpoint_store::assemble(cut.devices));
                auto z = r.read("z", 0, 1), b = r.read("b", 3, 1);
                check(z == byte_buffer(512, 42) || (operation == 0 && z == byte_buffer(512)), "reset atomicity");
                check(b == byte_buffer(512, 19) || (operation == 1 && b == byte_buffer(512, 23)), "block atomicity");
                if (ack && operation == 0)
                {
                    check(z == byte_buffer(512), "acknowledged reset survives");
                }
                if (ack && operation == 1)
                {
                    check(b == byte_buffer(512, 23), "acknowledged overwrite survives");
                }
            }
        }
    }
}

void oracle_histories()
{
    // Oracle records only API-visible block values, never physical mappings,
    // checkpoint generations, parity, or the engine's recovery decisions.
    for (auto config : layouts)
    {
        for (std::uint32_t seed = 0; seed < 4; ++seed)
        {
            std::mt19937 rng(seed);
            test_rig rig(config);
            auto e = std::make_unique<legacy_engine>(rig.create(), device_geometry{}, 5);
            e->create_volume("v", volume_mode::conventional, 3);
            std::vector<byte_buffer> oracle(20, byte_buffer(512));
            for (int step = 0; step < 60; ++step)
            {
                auto address = rng() % oracle.size();
                auto op = rng() % 6;
                if (op < 3)
                {
                    byte_buffer data(512, static_cast<std::uint8_t>(rng()));
                    e->write("v", address, data);
                    oracle[address] = data;
                }
                else if (op == 3)
                {
                    e->discard("v", address, 1);
                    oracle[address] = byte_buffer(512);
                }
                else if (op == 4)
                {
                    e->destage("v", 3);
                }
                else
                {
                    e.reset();
                    rig.restart();
                    e = std::make_unique<legacy_engine>(checkpoint_store::assemble(rig.devices));
                }
                for (std::size_t i = 0; i < oracle.size(); ++i)
                {
                    check(e->read("v", i, 1) == oracle[i], "seeded logical oracle mismatch");
                }
            }
        }
    }
}

void frontend_tests()
{
    test_rig rig({raid_layout::mirror, 2});
    device_geometry g;
    g.block_size = 4096;
    legacy_engine e(rig.create(), g, 4);
    e.create_volume("v", volume_mode::zoned, 2);
    frontend_request r{opcode::append, "v", 0, 8, byte_buffer(4096, 5)};
    check(dispatch(e, r).append_sector == 0, "append frontend units");
    check(dispatch(e, r).append_sector == 8, "append frontend offset");
    r = {opcode::report, "v", 0, 0, {}};
    auto report = dispatch(e, r).zones;
    check(
        report.size() == 2 && report[0].wp_sector == 16 && report[1].start_sector == 256
            && report[0].capacity_sectors == 224,
        "zone report units"
    );
    r = {opcode::read, "v", 8, 8, {}};
    check(dispatch(e, r).data == byte_buffer(4096, 5), "read frontend units");
    r.sector = 1;
    rejects([&] { dispatch(e, r); });
    r = {opcode::reset, "v", 0, 8, {}};
    rejects([&] { dispatch(e, r); });
    r.sectors = 256;
    dispatch(e, r);
    check(e.read("v", 0, 1) == byte_buffer(4096), "frontend reset");
}

// The test fragments depend on one another; keep this order.
// clang-format off
#include "paged_index.inc"
#include "paged_block.inc"
#include "checkpointed_block.inc"
#include "pool_rebuild.inc"
#include "pool_balance.inc"
#include "native_checksums.inc"
#include "raid6_geometry_history.inc"
#include "control.inc"
// clang-format on
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::vector<std::pair<const char*, std::function<void()>>> cases{
            {"pool balance faults mirror complete", [] { pool_balance_faults(0, false); }},
            {"pool balance faults mirror cancel", [] { pool_balance_faults(0, true); }},
            {"pool balance faults raid5 complete", [] { pool_balance_faults(1, false); }},
            {"pool balance faults raid5 cancel", [] { pool_balance_faults(1, true); }},
            {"pool balance faults raid6 complete", [] { pool_balance_faults(2, false); }},
            {"pool balance faults raid6 cancel", [] { pool_balance_faults(2, true); }},
            {"pool balance format", pool_balance_format_tests},
            {"pool balance", pool_balance_tests},
            {"live pool replacement enrollment faults", live_pool_replacement_enrollment_faults},
            {"live pool replacement restarts", live_pool_replacement_restarts},
            {"live pool replacement concurrency", live_pool_replacement_concurrency},
            {"live pool replacement", live_pool_replacement_tests},
            {"checkpointed large summary", checkpointed_large_summary},
            {"checkpointed format", checkpointed_format_faults},
            {"fragment reads and writeback", fragment_and_writeback_tests},
            {"joined block checkpoints", joined_block_checkpoints},
            {"packed array faults", [] { paged_block_faults(true, true, true); }},
            {"packed pool faults", [] { pool_block_faults(true, true, true, true); }},
            {"checkpointed boundaries", checkpointed_recovery_boundaries},
            {"checkpointed array faults", [] { paged_block_faults(true, true); }},
            {"checkpointed pool faults", [] { pool_block_faults(true, true, true); }},
            {"checkpointed scaling", [] { paged_block_scaling(true); }},
            {"checkpointed rebuild", [] { paged_block_rebuild(true); }},
            {"checkpointed concurrency", [] { paged_block_concurrency(true, true); }},
            {"checkpointed block", [] { paged_block_tests(true); }},
            {"control socket", control_socket_tests},
            {"control concurrency", control_concurrency_tests},
            {"live pool leases", live_pool_lease_tests},
            {"live pool faults", [] { native_pool_faults(true); }},
            {"double paged array faults", [] { paged_block_faults(true); }},
            {"double paged pool faults", [] { pool_block_faults(true, true); }},
            {"native checksums concurrency", [] { paged_block_concurrency(true); }},
            {"native checksums rebuild faults", native_checksum_rebuild_faults},
            {"native checksums geometry", native_checksum_geometry},
            {"RAID6 geometry history", raid6_geometry_history},
            {"native checksums faults", native_checksum_faults},
            {"native checksums batches", native_checksum_batches},
            {"native checksums scaling", native_checksum_scaling},
            {"native checksums rebuild", native_checksum_rebuild},
            {"native checksums pool", native_checksum_pool},
            {"paged pool block faults", [] { pool_block_faults(true); }},
            {"paged block concurrency", [] { paged_block_concurrency(); }},
            {"paged block rebuild", [] { paged_block_rebuild(); }},
            {"paged block rebuild faults", paged_block_rebuild_faults},
            {"paged block scaling", [] { paged_block_scaling(); }},
            {"paged block", [] { paged_block_tests(); }},
            {"paged block faults", [] { paged_block_faults(); }},
            {"batched metadata IO",
             []
             {
                 batched_metadata_io();
                 cold_metadata_replica_distribution();
             }},
            {"parallel checkpoint fault", parallel_checkpoint_fault},
            {"paged index", paged_index_tests},
            {"paged index faults", paged_index_faults},
            {"base", base_tests},
            {"device", device_tests},
            {"file device", file_device_tests},
            {"physical zones", physical_zone_tests},
            {"pool block open budget", pool_block_open_budget},
            {"physical report hot paths", physical_report_hot_paths},
            {"raid", raid_tests},
            {"store faults", store_faults},
            {"file zoned", file_zoned_tests},
            {"Linux guards", linux_guard_tests},
            {"store corruption", corrupt_store_tests},
            {"engine", engine_tests},
            {"block pressure", block_pressure},
            {"member maintenance", maintenance_tests},
            {"maintenance step restarts", maintenance_step_restarts},
            {"maintenance faults", maintenance_faults},
            {"corrupt rebuild progress", corrupt_rebuild_progress},
            {"native stripe streaming",
             []
             {
                 native_stripe_stream_tests();
                 native_stripe_large_run();
                 native_stripe_verify_on_read();
                 native_stripe_pipeline();
             }},
            {"native placement", native_tests},
            {"native faults", native_faults},
            {"native volumes", native_volume_tests},
            {"native replicated tails", native_tail_tests},
            {"native replacement", native_replacement_tests},
            {"native replacement faults", native_replacement_faults},
            {"native replacement interference", native_replacement_interference},
            {"native replacement foreground", native_replacement_foreground_faults},
            {"native replacement resources", native_replacement_resources},
            {"native replacement scan budget", native_replacement_scan_budget},
            {"native replacement scan mutations", native_replacement_scan_mutations},
            {"record cache", record_cache_tests},
            {"block cache", block_cache_tests},
            {"deferred IO", deferred_io_tests},
            {"incremental GC", incremental_gc_tests},
            {"physical block", physical_block_tests},
            {"physical block faults", [] { physical_block_faults(false); }},
            {"cache HDD faults", [] { physical_block_faults(true); }},
            {"shared native volumes", shared_native_volume_tests},
            {"native multi-group pool", native_pool_tests},
            {"full-zone append bounds", full_zone_append_bounds},
            {"pool frontend", pool_frontend_tests},
            {"pool block translation", pool_block_tests},
            {"pool block faults", [] { pool_block_faults(); }},
            {"native multi-group faults", [] { native_pool_faults(); }},
            {"native multi-group format", native_pool_format_faults},
            {"native maintenance", native_maintenance_tests},
            {"native maintenance faults", native_maintenance_faults},
            {"native maintenance preemption", native_maintenance_preemption},
            {"engine crashes", engine_crashes},
            {"oracle histories", oracle_histories},
            {"frontend", frontend_tests},
            {"paged checksum width", paged_checksum_width},
            {"maintenance index replicas", maintenance_index_replicas},
            {"maintenance index foreground write", maintenance_index_foreground_write},
            {"offline translated growth", offline_translated_growth}
        };
        unsigned shard = 0, shards = 1;
        bool list = argc == 2 && std::string_view(argv[1]) == "--list";
        bool partitioned = argc >= 2 && std::string_view(argv[1]) == "--shard";
        if (partitioned)
        {
            require(
                argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--list"),
                errc::invalid,
                "usage: --shard INDEX COUNT [--list]"
            );
            auto number = [](const char* text)
            {
                unsigned result = 0;
                std::string_view value(text);
                auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
                require(
                    error == std::errc{} && end == value.data() + value.size(),
                    errc::invalid,
                    "invalid shard number"
                );
                return result;
            };
            shard = number(argv[2]);
            shards = number(argv[3]);
            list = argc == 5;
            require(shards && shards <= cases.size() && shard < shards, errc::bounds, "invalid test shard");
        }
        else
        {
            require(argc <= 2, errc::invalid, "usage: [FILTER | --list | --shard INDEX COUNT [--list]]");
        }
        bool selected = false;
        for (std::size_t i = 0; i < cases.size(); ++i)
        {
            const auto& [name, run] = cases[i];
            if (partitioned ? i % shards != shard
                            : (!list && argc == 2 && std::string(name).find(argv[1]) == std::string::npos))
            {
                continue;
            }
            selected = true;
            if (list)
            {
                std::cout << name << '\n';
                continue;
            }
            std::cout << "RUN " << name << std::endl;
            run();
        }
        if (list)
        {
            return 0;
        }
        check(selected, "test filter must select at least one test");
        std::cout << "PASS " << checks << " assertions\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "FAIL after " << checks << " assertions: " << e.what() << '\n';
        return 1;
    }
}
