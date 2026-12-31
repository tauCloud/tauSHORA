#include <tau/shora/device/member_timing.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <ranges>
#include <thread>

namespace tau::shora::test
{
namespace
{
void backing_blocks()
{
    namespace fs = std::filesystem;
    temp_directory dir;
    const auto root = dir.path.string();
    const auto disk = dir.path / "disk";
    const auto queue = disk / "queue";
    fs::create_directories(queue);
    fs::create_directories(disk / "part");
    fs::create_directory_symlink(disk, dir.path / "8:0");
    fs::create_directory_symlink(disk / "part", dir.path / "8:1");
    std::ofstream(disk / "part/partition") << "1\n";
    std::ofstream(queue / "logical_block_size") << "512\n";
    check(backing_block_size(8, 0, root) == 4096, "logical sector selected without physical geometry");
    std::ofstream(queue / "physical_block_size") << "4096\n";
    check(backing_block_size(8, 1, root) == 4096, "512e partition");
    std::ofstream(queue / "physical_block_size") << "512\n";
    check(backing_block_size(8, 0, root) == 512 && backing_block_size(8, 1, root) == 512, "parent queue");
    fs::create_directory_symlink(disk, dir.path / "0:1");
    check(backing_block_size(0, 1, root) == 4096 && backing_block_size(8, 2, root) == 4096, "unknown storage");
    const auto stacked = dir.path / "253:0";
    fs::create_directories(stacked / "queue");
    fs::create_directories(stacked / "slaves");
    fs::create_directory_symlink(disk, stacked / "slaves/disk");
    std::ofstream(stacked / "queue/physical_block_size") << "4096\n";
    check(backing_block_size(253, 0, root) == 4096, "used a lower queue");
    std::ofstream(stacked / "queue/physical_block_size") << "512\n";
    check(backing_block_size(253, 0, root) == 512, "ignored stacked queue");
    std::ofstream(queue / "physical_block_size") << "512x\n";
    check(backing_block_size(8, 1, root) == 4096, "unrecognized physical geometry");
}

void transfer_limits(storage_device& device)
{
    const byte_buffer bytes(2_MiB + 4_KiB, 19);
    rejects([&] { device.read(0, bytes.size()); });
    rejects([&] { device.write(0, bytes); });
    rejects([&] { device.write_durable(0, bytes); });
    rejects([&] { device.write_fua(0, bytes); });
    if (auto* direct = dynamic_cast<direct_access*>(&device))
    {
        rejects([&] { direct->begin_read(0, bytes.size()); });
        rejects([&] { direct->begin_write(0, bytes.size()); });
    }
    if (auto* zoned = dynamic_cast<zoned_device*>(&device))
    {
        const byte_buffer oversized(64_MiB + 4_KiB);
        rejects([&] { zoned->write_run(0, oversized, false); });
        rejects([&] { zoned->verify_run(0, oversized); });
        check(!zoned->report_zone(0).wp, "oversize refusal precedes pointer advance");
        zoned->write_run(0, bytes, false);
        zoned->verify_run(0, bytes);
    }
    else
    {
        device.write_range(0, bytes);
    }
    device.flush();
    check(device.read_range(0, bytes.size()) == bytes, "bounded transfers preserve a large range");
}
} // namespace

void device_tests()
{
    backing_blocks();
    auto m = std::make_shared<media_image>("m", 128);
    auto s = std::make_shared<simulation_scheduler>();
    memory_device dev(m, s);
    memory_device large(std::make_shared<media_image>("large", 4_MiB), s);
    transfer_limits(large);
    const physical_geometry geometry{4096, 1024, 1024, 1, 1};
    memory_zoned_device zoned(std::make_shared<zoned_media_image>("zone", geometry, 1), s);
    transfer_limits(zoned);
    temp_directory dir;
    transfer_limits(*file_device::create((dir.path / "large").string(), 4_MiB));
    auto file = file_zoned_device::create((dir.path / "zone").string(), geometry, 1, 4_MiB);
    transfer_limits(*file);
    transfer_limits(*file->metadata());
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
        device.write(std::uint64_t{8} * sector, byte_buffer(sector, 23));
        device.manage_zone(1, zone_op::close);
        rejects([&] { device.manage_zone(2, zone_op::open); });
        device.manage_zone(0, zone_op::finish);
        check(device.report_zones()[0].wp == std::uint64_t{6} * sector, "physical finish reaches capacity");
        rejects([&] { device.write(std::uint64_t{6} * sector, byte_buffer(sector)); });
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
        rejects([&] { device.write(sector, byte_buffer(std::size_t{6} * sector)); });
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
                        cut.write(0, byte_buffer(std::size_t{2} * sector, 31));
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
                auto bytes = restarted.read(0, std::size_t{2} * sector);
                check(
                    wp <= std::uint64_t{2} * sector && wp % sector == 0,
                    "physical crash pointer remains sector-aligned"
                );
                if (ack)
                {
                    check(
                        wp == std::uint64_t{2} * sector && bytes == byte_buffer(std::size_t{2} * sector, 31),
                        "acknowledged physical flush persists data"
                    );
                }
                observed_pointer_ahead |= wp && bytes != byte_buffer(std::size_t{2} * sector, 31);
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
            reorder.report_zones()[0].wp == std::uint64_t{2} * sector && reorder.read(0, sector) == byte_buffer(sector)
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
                check(
                    wp == 0 || wp == std::uint64_t{2} * sector,
                    "interrupted physical reset retains old or new pointer"
                );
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

namespace
{
void member_timing_tests()
{
    using enum member_io_op;
    member_io_timing timing;
    const member_io_view metadata{&timing, true};
    const member_io_view data{&timing};
    auto stats = [&](member_io_op op) { return timing.snapshot()[static_cast<std::size_t>(op)]; };
    check(!timing.enabled(), "member timings start disabled");
    member_io_timer disabled(&timing);
    timing.enable();
    disabled.finish(data.read(), 4096, 4096);
    check(stats(data_read).calls == 0, "enabling does not time a previous request");
    member_io_timer in_flight(&timing);
    timing.enable(false);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    errno = EOPNOTSUPP;
    in_flight.finish(metadata.write(true), 4096, -1);
    check(errno == EOPNOTSUPP, "measuring a failed durable write preserves fallback errno");
    in_flight.finish(metadata.write(true), 4096, 4096);
    auto failed = stats(metadata_fua);
    check(
        failed.calls == 1 && failed.failures == 1 && failed.failed_bytes == 4096 && failed.bytes == 0
            && failed.max_ns > 0 && failed.max_ns == failed.total_ns,
        "in-flight samples recorded exactly once regardless of subsequent switch changes"
    );
    timing.enable();
    member_io_timer(&timing).finish(metadata.read(), 8192, 4096);
    member_io_timer(&timing).finish(metadata.write(false), 4096, 4096);
    member_io_timer(&timing).finish(data.write(true), 8192, 8192);
    const auto short_read = stats(metadata_read);
    check(
        short_read.failures == 1 && short_read.bytes == 0 && short_read.failed_bytes == 8192
            && stats(metadata_write).bytes == 4096 && stats(data_fua).bytes == 8192,
        "short transfers report the full failed request and member views use independent counters"
    );
    for (auto op : {flush, zone_report, zone_open, zone_close, zone_finish, zone_reset})
    {
        member_io_timer(&timing).finish(op, 0, 0);
        member_io_timer(&timing).finish(op, 0, -1);
        const auto result = stats(op);
        check(
            result.calls == 2 && result.failures == 1 && result.bytes == 0 && result.failed_bytes == 0,
            "command samples never count transfer bytes"
        );
    }

    constexpr std::size_t writers = 4;
    constexpr std::size_t attempts = 1024;
    std::atomic<std::size_t> active{writers};
    std::vector<std::jthread> threads;
    threads.reserve(writers);
    for (std::size_t i = 0; i < writers; ++i)
    {
        threads.emplace_back(
            [&]
            {
                for (std::size_t n = 0; n < attempts; ++n)
                {
                    member_io_timer(&timing).finish(data.write(false), 4096, n % 2 == 0 ? 4096 : -1);
                }
                --active;
            }
        );
    }
    bool coherent = true;
    do
    {
        const auto sample = stats(data_write);
        coherent = coherent && sample.failures <= sample.calls && sample.failed_bytes == sample.failures * 4096
                   && sample.bytes == (sample.calls - sample.failures) * 4096 && sample.max_ns <= sample.total_ns;
        std::this_thread::yield();
    } while (active.load() != 0);
    const auto writes = stats(data_write);
    check(
        coherent && writes.calls == writers * attempts && writes.failures == writers * attempts / 2
            && stats(metadata_fua).calls == 1,
        "concurrent snapshots preserve counts, byte partitions and lifetime peaks"
    );
}
} // namespace

void linux_guard_tests()
{
    member_timing_tests();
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
    {
        auto sparse = file_device::create((dir.path / "sparse").string(), 8_MiB);
        check(sparse->is_zero(0, 8_MiB), "sparse device reads as zero");
        sparse->write(2_MiB - 1, byte_buffer{7, 3});
        sparse->write(7_MiB, byte_buffer{2});
        check(!sparse->is_zero(1, 2_MiB - 1) && !sparse->is_zero(2_MiB, 1), "zero check catches edge bytes");
        check(sparse->is_zero(2_MiB + 1, 5_MiB - 1), "partial allocated pages and a hole");
        check(!sparse->is_zero(2_MiB + 1, 5_MiB), "zero check catches later extent before flush");
        check(sparse->is_zero(8_MiB, 0), "empty end range");
        rejects([&] { (void)sparse->is_zero(1, UINT64_MAX); });
        sparse->flush();
        check(!sparse->is_zero(3_MiB, 5_MiB), "zero check catches later durable extent");
    }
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
            bool inherited_blocked = false;
            bool second_open_blocked = false;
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
        files.reserve(paths.size());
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
            files.reserve(paths.size());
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
    for (auto& path : std::views::reverse(paths))
    {
        files.push_back(file_device::open(path));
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
        auto file = file_zoned_device::create(path, g, 4, 1_MiB);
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
    auto pointer_offset = file_device::data_offset + 8192 + 1_MiB;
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
} // namespace tau::shora::test
