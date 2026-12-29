// Volatile write cache, FUA, power-cut policies and pointer models of the simulator
// (RFC 0023 S1-2), and the fsync-free pointer records of the file emulator.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
constexpr std::array cut_policies{
    power_cut_policy::drop_all,
    power_cut_policy::persist_all,
    power_cut_policy::prefix,
    power_cut_policy::random_subset
};

constexpr std::array fault_kinds{
    fault_kind::crash_before,
    fault_kind::crash_after,
    fault_kind::torn,
    fault_kind::dropped,
    fault_kind::io_error
};

// Write i holds 1 KiB of value i + 1 at offset i KiB.
std::shared_ptr<memory_device> four_cached_writes(const std::shared_ptr<media_image>& media)
{
    auto device = std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>());
    for (std::uint8_t i = 0; i < 4; ++i)
    {
        device->write(i * 1024ULL, byte_buffer(1024, i + 1));
    }
    return device;
}

// Bytes of write i that reached `image`; a cut keeps a sector prefix of each write.
std::size_t persisted_bytes(const media_image& image, std::uint8_t i)
{
    auto bytes = std::span(image.bytes).subspan(i * 1024ULL, 1024);
    auto n = static_cast<std::size_t>(std::ranges::find_if(bytes, [&](auto b) { return b != i + 1; }) - bytes.begin());
    check(
        std::all_of(bytes.begin() + static_cast<std::ptrdiff_t>(n), bytes.end(), [](auto b) { return b == 0; }),
        "a power cut keeps a prefix of each cached write"
    );
    check(n % 512 == 0, "a power cut tears writes only at sector boundaries");
    return n;
}

void check_policy_outcome(power_cut_policy policy, const std::vector<std::size_t>& kept)
{
    auto whole = [](auto n) { return n == 1024; };
    auto none = [](auto n) { return n == 0; };
    switch (policy)
    {
        case power_cut_policy::drop_all:
            check(std::ranges::all_of(kept, none), "drop_all loses every cached write");
            break;
        case power_cut_policy::persist_all:
            check(std::ranges::all_of(kept, whole), "persist_all keeps every cached write");
            break;
        case power_cut_policy::prefix:
        {
            auto first = std::ranges::find_if_not(kept, whole);
            check(
                first == kept.end() || std::all_of(first + 1, kept.end(), none),
                "prefix keeps whole writes in submission order, then at most one torn write"
            );
            break;
        }
        case power_cut_policy::random_subset:
            check(
                std::ranges::all_of(kept, [&](auto n) { return whole(n) || none(n); }),
                "random_subset keeps or loses whole writes"
            );
            break;
    }
}
} // namespace

void volatile_cache_tests()
{
    const byte_buffer clean(8192);
    std::set<std::vector<std::size_t>> prefixes;
    std::set<std::vector<std::size_t>> subsets;
    for (auto policy : cut_policies)
    {
        for (std::uint64_t seed = 0; seed < 16; ++seed)
        {
            auto media = std::make_shared<media_image>("cache", clean.size());
            auto device = four_cached_writes(media);
            auto cached = device->read(0, 4096);
            auto image = device->crash_image(policy, seed);
            check(
                media->bytes == clean && device->read(0, 4096) == cached && device->unpersisted().size() == 4,
                "crash_image leaves the device and its media unchanged"
            );
            check(device->crash_image(policy, seed)->bytes == image->bytes, "a cut is deterministic for its seed");
            std::vector<std::size_t> kept;
            kept.reserve(4);
            for (std::uint8_t i = 0; i < 4; ++i)
            {
                kept.push_back(persisted_bytes(*image, i));
            }
            check_policy_outcome(policy, kept);
            if (policy == power_cut_policy::prefix)
            {
                prefixes.insert(kept);
            }
            if (policy == power_cut_policy::random_subset)
            {
                subsets.insert(kept);
            }
            auto lost = device->power_cut(policy, seed);
            check(media->bytes == image->bytes, "power_cut applies exactly what crash_image predicts");
            check(
                std::cmp_equal(lost.size(), std::ranges::count_if(kept, [](auto n) { return n < 1024; }))
                    && device->unpersisted().empty(),
                "power_cut reports the writes it lost and empties the cache"
            );
        }
    }
    check(
        prefixes.size() > 3
            && std::ranges::any_of(prefixes, [](const auto& k) { return std::ranges::count(k, 512) > 0; }),
        "prefix seeds explore several cut points, torn ones included"
    );
    check(subsets.size() > 3, "random_subset seeds explore several subsets");

    // Overlapping cached writes persist in submission order.
    {
        auto media = std::make_shared<media_image>("overlap", 1024);
        memory_device device(media, std::make_shared<simulation_scheduler>());
        device.write(0, byte_buffer(512, 5));
        device.write(0, byte_buffer(512, 6));
        device.power_cut(power_cut_policy::persist_all);
        check(device.read(0, 512) == byte_buffer(512, 6), "the newest cached write wins an overlap");
    }

    // FUA persists only its own write, and older cached bytes never overwrite it.
    {
        auto media = std::make_shared<media_image>("fua", 4096);
        memory_device device(media, std::make_shared<simulation_scheduler>());
        device.write(0, byte_buffer(1024, 1));
        device.write_fua(512, byte_buffer(1024, 2));
        check(
            std::all_of(media->bytes.begin(), media->bytes.begin() + 512, [](auto b) { return b == 0; })
                && std::all_of(media->bytes.begin() + 512, media->bytes.begin() + 1536, [](auto b) { return b == 2; }),
            "FUA persists only its own write"
        );
        check(device.unpersisted() == std::vector<std::uint64_t>{0}, "the cached write stays cached");
        device.flush();
        check(
            device.read(0, 512) == byte_buffer(512, 1) && device.read(512, 1024) == byte_buffer(1024, 2),
            "an older cached write never overwrites a FUA write"
        );
        device.write(2048, byte_buffer(512, 3));
        device.write_fua(3072, byte_buffer(512, 4));
        device.power_cut();
        check(
            device.read(2048, 512) == byte_buffer(512) && device.read(3072, 512) == byte_buffer(512, 4),
            "a FUA write survives a power cut that drops the cache"
        );
    }
    for (auto fault : fault_kinds)
    {
        auto media = std::make_shared<media_image>("fua-fault", 2048);
        auto scheduler = std::make_shared<simulation_scheduler>();
        memory_device device(media, scheduler);
        scheduler->plan = fault_plan{0, fault, 512};
        try
        {
            device.write_fua(0, byte_buffer(1024, 7));
            check(false, "the planned FUA fault fires");
        }
        catch (const power_cut_event&)
        {
        }
        catch (const error& e)
        {
            check(e.code == errc::io && fault == fault_kind::io_error, "expected injected FUA write error");
        }
        auto n = std::ranges::count(media->bytes, 7);
        auto expected = fault == fault_kind::crash_after ? 1024 : fault == fault_kind::torn ? 512 : 0;
        check(n == expected, "a FUA fault persists nothing, a torn prefix or the whole write");
    }

    // A device without its own FUA drains its cache with the write (write_durable).
    {
        auto media = std::make_shared<media_image>("default-fua", 2048);
        parallel_metadata_device device(media);
        device.write(0, byte_buffer(512, 8));
        device.write_fua(1024, byte_buffer(512, 9));
        device.dev.power_cut();
        check(
            device.read(0, 512) == byte_buffer(512, 8) && device.read(1024, 512) == byte_buffer(512, 9),
            "the default FUA makes earlier cached writes durable as well"
        );
    }
}

void pointer_model_tests()
{
    using model = memory_zoned_device::pointer_model;
    const physical_geometry g{512, 8, 6, 2, 4};
    const std::uint64_t zone_bytes = 8ULL * 512;
    for (auto pointers : {model::durable_at_submit, model::follows_data})
    {
        const bool follows = pointers == model::follows_data;
        for (auto policy : cut_policies)
        {
            for (std::uint64_t seed = 0; seed < 8; ++seed)
            {
                auto media = std::make_shared<zoned_media_image>("zoned", g, 2);
                memory_zoned_device device(media, std::make_shared<simulation_scheduler>(), pointers);
                device.write(0, byte_buffer(512, 1));
                device.write(512, byte_buffer(1024, 2));
                device.flush();
                device.write(1536, byte_buffer(512, 3));
                device.write(2048, byte_buffer(512, 4));
                device.write(zone_bytes, byte_buffer(1024, 5));
                check(device.report_zones()[0].wp == 2560, "a device reports its live pointer");
                check(
                    media->zones[0].wp == (follows ? 1536U : 2560U)
                        && media->zones[0].state == (follows ? zone_state::closed : zone_state::implicit_open),
                    "the durable pointer leads cached data only with durable_at_submit"
                );
                auto image = device.crash_image(policy, seed);
                memory_zoned_device restarted(image, std::make_shared<simulation_scheduler>(), pointers);
                auto zones = restarted.report_zones();
                const std::array<std::uint64_t, 2> live{2560, 1024};
                for (std::uint32_t z = 0; z < 2; ++z)
                {
                    auto wp = zones[z].wp;
                    if (!follows)
                    {
                        check(wp == live[z], "durable_at_submit keeps the submitted pointer after any cut");
                        continue;
                    }
                    check(wp <= live[z] && wp % 512 == 0, "follows_data never moves a pointer past its writes");
                    check(z || wp >= 1536, "a flushed pointer survives every cut");
                    if (policy == power_cut_policy::persist_all)
                    {
                        check(wp == live[z], "persist_all keeps the live pointer");
                    }
                    if (policy == power_cut_policy::drop_all)
                    {
                        check(wp == (z ? 0U : 1536U), "drop_all keeps the flushed pointer");
                    }
                    byte_buffer expected;
                    for (auto [length, value] :
                         z ? std::vector<std::pair<std::size_t, std::uint8_t>>{{1024, 5}}
                           : std::vector<std::pair<std::size_t, std::uint8_t>>{{512, 1}, {1024, 2}, {512, 3}, {512, 4}})
                    {
                        expected.insert(expected.end(), length, value);
                    }
                    expected.resize(static_cast<std::size_t>(wp));
                    check(
                        restarted.read(z * zone_bytes, static_cast<std::size_t>(wp)) == expected,
                        "follows_data: every byte below the pointer is durable"
                    );
                }
            }
        }

        // Out-of-order persistence: the pointer stops at the first hole.
        auto media = std::make_shared<zoned_media_image>("holes", g, 1);
        memory_zoned_device device(media, std::make_shared<simulation_scheduler>(), pointers);
        device.write(0, byte_buffer(512, 1));
        device.write(512, byte_buffer(512, 2));
        device.persist_pending(1);
        check(media->zones[0].wp == (follows ? 0U : 1024U), "a later persisted write does not move the pointer");
        device.persist_pending(0);
        check(media->zones[0].wp == 1024, "closing the hole moves the pointer");
        // FUA data is durable at once; its pointer still waits for earlier cached writes.
        device.write(1024, byte_buffer(512, 3));
        device.write_fua(1536, byte_buffer(512, 4));
        check(media->zones[0].wp == (follows ? 1024U : 2048U), "a FUA write cannot carry the pointer over a hole");
        device.flush();
        device.write_fua(2048, byte_buffer(512, 5));
        check(media->zones[0].wp == 2560, "a FUA write after a flush moves the durable pointer");
        // Zone commands persist at submit; finish and reset drain the cache first.
        device.write(2560, byte_buffer(512, 6));
        device.manage_zone(0, zone_op::finish);
        check(media->zones[0].wp == 3072 && media->zones[0].state == zone_state::full, "finish is durable");
        device.manage_zone(0, zone_op::reset);
        device.write(0, byte_buffer(512, 7));
        device.manage_zone(0, zone_op::close);
        check(
            device.report_zones()[0].state == zone_state::closed && media->zones[0].wp == (follows ? 0U : 512U)
                && media->zones[0].state == (follows ? zone_state::empty : zone_state::closed),
            "close persists at submit without moving the durable pointer past cached data"
        );
        device.power_cut(power_cut_policy::persist_all);
        check(
            device.report_zones()[0].wp == 512 && media->zones[0].wp == 512,
            "a power cut restarts the device from its durable pointer"
        );

        // A crash during a write never leaves a follows_data pointer ahead of the data,
        // and a data command that completed before the crash stays visible.
        for (bool fua : {false, true})
        {
            for (auto fault : fault_kinds)
            {
                for (std::size_t event = 0; event < 2; ++event)
                {
                    auto image = std::make_shared<zoned_media_image>("fault", g, 1);
                    auto scheduler = std::make_shared<simulation_scheduler>();
                    memory_zoned_device cut(image, scheduler, pointers);
                    scheduler->plan = fault_plan{event, fault, 512};
                    try
                    {
                        if (fua)
                        {
                            cut.write_fua(0, byte_buffer(1024, 9));
                        }
                        else
                        {
                            cut.write(0, byte_buffer(1024, 9));
                        }
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected injected physical error");
                    }
                    for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
                    {
                        auto crashed = cut.crash_image(policy, 0);
                        auto wp = crashed->zones[0].wp;
                        auto durable = std::ranges::count(std::span(crashed->data->bytes).first(wp), 9);
                        if (!follows)
                        {
                            continue;
                        }
                        check(
                            std::cmp_equal(durable, wp),
                            "a crashed write leaves a follows_data pointer at durable data"
                        );
                        const bool completed = event == 1 && fault == fault_kind::crash_after;
                        check(
                            !completed || (fua || policy == power_cut_policy::persist_all) == (wp == 1024),
                            "a write completed before the crash persists with its pointer"
                        );
                    }
                }
            }
        }
    }
}

void file_zoned_flush_tests()
{
    temp_directory dir;
    auto path = (dir.path / "zoned").string();
    const physical_geometry g{512, 32, 28, 2, 4};
    const std::uint64_t metadata_bytes = 1_MiB;
    {
        auto file = file_zoned_device::create(path, g, 4, metadata_bytes);
        auto fsyncs = file->flush_count();
        for (std::uint8_t i = 0; i < 8; ++i)
        {
            file->write(i * 512ULL, byte_buffer(512, i + 1));
        }
        file->manage_zone(1, zone_op::open);
        file->manage_zone(1, zone_op::close);
        check(file->flush_count() == fsyncs, "file_zoned writes, open and close issue no fsync");
        file->flush();
        check(file->flush_count() == fsyncs + 1, "file_zoned flush is one fsync");
        file->write(4096, byte_buffer(512, 9));
        file->write(4608, byte_buffer(512, 10));
        file->write(5120, byte_buffer(512, 11));
        check(file->flush_count() == fsyncs + 1, "writes after a flush issue no fsync");
        file->manage_zone(2, zone_op::finish);
        check(file->flush_count() == fsyncs + 3, "finish drains the data and persists its pointer");
        check(
            file->report_zones()[0].wp == 5632 && file->report_zones()[2].state == zone_state::full,
            "the device reports unflushed pointers"
        );
    }
    // Zone 0's unflushed records reused one slot, so the other still holds the flushed record.
    const auto slots = file_device::data_offset + 8192 + metadata_bytes;
    auto image = (dir.path / "image").string();
    std::filesystem::copy_file(path, image);
    auto open_with_damaged_slot = [&](std::uint64_t slot)
    {
        std::filesystem::remove(path);
        std::filesystem::copy_file(image, path);
        auto fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        check(fd >= 0, "open zoned slot fixture");
        std::uint8_t bad = 0;
        check(::pwrite(fd, &bad, 1, static_cast<off_t>(slots + slot * 4096)) == 1, "damage zone pointer slot");
        ::close(fd);
        return file_zoned_device::open(path)->report_zones()[0].wp;
    };
    check(open_with_damaged_slot(0) == 4096, "a lost unflushed record falls back to the flushed pointer");
    check(open_with_damaged_slot(1) == 5632, "the newest record is in the slot the flushed one does not use");
    {
        auto file = file_zoned_device::open(path, true);
        check(file->flush_count() == 1, "a writable open makes the loaded pointers durable");
        check(file->read(4096, 1536) != byte_buffer(1536), "unflushed data reaches the file without fsync");
    }
    check(file_zoned_device::open(path)->flush_count() == 0, "a read-only open issues no fsync");

    // A volatile change of condition must leave both pointer slots
    // untouched, even on the first CLOSE after a whole-file barrier.
    {
        auto member = file_zoned_device::open(path, true, true, true);
        const auto records = [&]
        {
            std::ifstream raw(path, std::ios::binary);
            raw.seekg(slots);
            byte_buffer copy(16_KiB);
            raw.read(reinterpret_cast<char*>(copy.data()), copy.size());
            check(raw.good(), "read pointer records");
            return copy;
        };
        member->write(5632, byte_buffer(512, 12));
        const auto pending = records();
        member->manage_zone(0, zone_op::close);
        check(records() == pending, "CLOSE rewrote the pending pointer");
        member->flush();
        const auto count = member->flush_count();
        member->manage_zone(0, zone_op::open);
        member->manage_zone(1, zone_op::open);
        rejects([&] { member->manage_zone(3, zone_op::open); });
        member->manage_zone(0, zone_op::close);
        member->manage_zone(1, zone_op::close);
        member->flush();
        check(records() == pending && member->flush_count() == count, "volatile zone state dirtied a member");
    }
    auto saved = file_zoned_device::open(path);
    auto zones = saved->report_zones();
    check(
        zones[0].state == zone_state::closed && zones[0].wp == 6144 && zones[1].state == zone_state::empty
            && saved->read(5632, 512) == byte_buffer(512, 12),
        "reopen after volatile CLOSE"
    );
}

void file_zoned_retire_tests()
{
    temp_directory dir;
    auto path = (dir.path / "zoned").string();
    const physical_geometry g{512, 32, 28, 2, 4};
    const std::uint64_t metadata_bytes = 1_MiB;
    const auto slots = file_device::data_offset + 8192 + metadata_bytes;
    const std::uint64_t capacity = 28ULL * 512;
    {
        // Records: v3 and v5 in slot 1, flushed; v6 in slot 0, unflushed. Finish drains
        // first, so its record v7 goes to slot 1 and slot 0 keeps the pre-finish state.
        auto file = file_zoned_device::create(path, g, 4, metadata_bytes);
        file->write(0, byte_buffer(512, 1));
        file->write(512, byte_buffer(512, 2));
        file->flush();
        file->write(1024, byte_buffer(512, 3));
        file->manage_zone(0, zone_op::finish);
        // Zone 1: reset with an unflushed newest record lands the same way.
        file->write(16384, byte_buffer(512, 4));
        file->flush();
        file->write(16896, byte_buffer(512, 5));
        file->manage_zone(1, zone_op::reset);
        // Zones 2 and 3 are left open; reopening must not count them against max_open.
        file->write(32768, byte_buffer(512, 6));
        file->manage_zone(3, zone_op::open);
        file->flush();
    }
    auto image = (dir.path / "image").string();
    std::filesystem::copy_file(path, image);
    auto damaged = [&](std::uint32_t zone, std::uint64_t slot)
    {
        std::filesystem::remove(path);
        std::filesystem::copy_file(image, path);
        auto fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        check(fd >= 0, "open zoned retire fixture");
        std::uint8_t bad = 0;
        check(
            ::pwrite(fd, &bad, 1, static_cast<off_t>(slots + (2ULL * zone + slot) * 4096)) == 1,
            "damage zone pointer slot"
        );
        ::close(fd);
        return file_zoned_device::open(path)->report_zones()[zone];
    };
    check(damaged(0, 0).wp == capacity, "finish is durable in the slot the unflushed record did not use");
    check(damaged(0, 1).wp == 1536, "losing the finish record falls back to the drained pre-finish pointer");
    check(damaged(1, 0).wp == 0, "reset is durable in the slot the unflushed record did not use");
    check(damaged(1, 1).wp == 1024, "losing the reset record falls back to the drained pre-reset pointer");
    std::filesystem::remove(path);
    std::filesystem::copy_file(image, path);
    auto file = file_zoned_device::open(path, true);
    auto zones = file->report_zones();
    check(
        zones[2].state == zone_state::closed && zones[3].state == zone_state::empty && zones[2].wp == 512,
        "reopen maps open zones to closed, or empty without data"
    );
    file->manage_zone(0, zone_op::reset);
    file->manage_zone(1, zone_op::open);
    file->manage_zone(3, zone_op::open);
    check(
        file->report_zones()[1].state == zone_state::explicit_open
            && file->report_zones()[3].state == zone_state::explicit_open,
        "zones left open before a reopen do not hold open resources"
    );
}

// The file emulator's pointers under concurrent writes, zone commands and reports (S1-12b review): the
// array's queues, its commit thread and a foreground reclaim may reach one member at once. ThreadSanitizer
// runs it in CI.
void file_zoned_concurrency_tests()
{
    temp_directory dir;
    const physical_geometry g{512, 256, 256, 0, 0};
    auto file = file_zoned_device::create((dir.path / "zoned").string(), g, 4, 1_MiB);
    std::atomic<bool> done{false};
    std::thread writer(
        [&]
        {
            for (std::uint64_t i = 0; i < 256; ++i)
            {
                file->write(i * 512, byte_buffer(512, static_cast<std::uint8_t>(i)));
            }
            done = true;
        }
    );
    std::size_t reports = 0;
    while (!done)
    {
        const auto zones = file->report_zones();
        check(zones[0].wp % 512 == 0, "a report sees whole writes");
        file->manage_zone(2, zone_op::open);
        file->manage_zone(2, zone_op::close);
        ++reports;
    }
    writer.join();
    check(file->report_zones()[0].state == zone_state::full && reports > 0, "the zone filled while reported");
}
} // namespace tau::shora::test
