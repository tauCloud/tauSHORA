// The ublk lab's per-tag asynchronous service (RFC 0023 S1-16) without a kernel: a fake queue drives
// tag_slots through out-of-order and duplicate completions, and native_tags over a simulated array, with a
// sparse file standing in for the ublk character device's user-copy windows, through writes still in
// flight, reads, zone commands, invalid requests and a poison.
#include "../../apps/lab/ublk_tags.hpp"
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
// A ublk queue without a kernel: descriptors, and a sparse file at the tags' user-copy offsets.
struct fake_queue
{
    temp_directory directory;
    int fd = -1;
    std::vector<ublksrv_io_desc> descriptors;

    explicit fake_queue(unsigned depth)
        : descriptors(depth)
    {
        fd = ::open((directory.path / "ublkc").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        check(fd >= 0, "the fake character device opens");
    }

    fake_queue(const fake_queue&) = delete;
    fake_queue& operator=(const fake_queue&) = delete;
    fake_queue(fake_queue&&) = delete;
    fake_queue& operator=(fake_queue&&) = delete;

    ~fake_queue()
    {
        ::close(fd);
    }

    ublksrv_io_desc& set(unsigned tag, std::uint8_t op, std::uint64_t sector, std::uint32_t sectors, bool fua = false)
    {
        auto& io = descriptors[tag];
        io = {};
        io.op_flags = op | (fua ? UBLK_IO_F_FUA : 0U);
        io.start_sector = sector;
        io.nr_sectors = sectors;
        return io;
    }

    // What Linux would have placed in a write's window.
    void fill(unsigned tag, const byte_buffer& bytes) const
    {
        check(lab::copy_to_request(fd, bytes.data(), bytes.size(), lab::ublk_position(tag)) >= 0, "payload staged");
    }

    byte_buffer window(unsigned tag, std::size_t bytes) const
    {
        byte_buffer out(bytes);
        check(lab::copy_from_request(fd, out, lab::ublk_position(tag)), "window read");
        return out;
    }
};

void slot_state_machine()
{
    lab::tag_slots slots(4);
    std::vector<std::uint8_t*> buffers;
    for (unsigned tag = 0; tag < 4; ++tag)
    {
        auto& s = slots.begin(tag, UBLK_IO_OP_WRITE, 4096);
        s.request().data = s.buffer;
        buffers.push_back(s.buffer.data());
    }
    check(slots.running() == 4, "every started tag is running");
    bool twice = false;
    try
    {
        (void)slots.begin(1, UBLK_IO_OP_READ, 512);
    }
    catch (const error& e)
    {
        twice = e.code == errc::invalid;
    }
    check(twice, "a running tag cannot be started again");
    // Completions in any order, as an asynchronous backend delivers them.
    for (const unsigned tag : {2U, 0U})
    {
        auto& r = slots.at(tag).request();
        r.completed = true;
        r.done(r);
    }
    check(slots.take() == std::vector<unsigned>{2, 0}, "tags come back in completion order");
    check(slots.running() == 2 && slots.at(2).state == lab::tag_slots::phase::kernel, "taken tags belong to Linux");
    // A second `done` for a tag already handed back is ignored: never committed twice.
    slots.at(2).request().done(slots.at(2).request());
    check(slots.duplicates() == 1 && slots.take().empty(), "a duplicate completion commits nothing");
    check(
        slots.at(1).buffer.data() == buffers[1] && slots.at(3).buffer.data() == buffers[3],
        "a running tag's buffer stays where its request points until `done`"
    );
    lab::tag_slots::finish(slots.at(3), fail(errc::io, "failed"));
    auto& r = slots.at(1).request();
    r.completed = true;
    r.done(r);
    check(slots.take() == std::vector<unsigned>{3, 1} && slots.running() == 0, "every tag completes once");
    // A fetched tag starts again with a fresh request.
    auto& again = slots.begin(3, UBLK_IO_OP_READ, 512);
    check(
        !again.request().completed && again.request().result && again.buffer.size() == 512,
        "a refetched tag is reset"
    );
    // A late `done` for the previous fetch, arriving while the refetched tag runs, is not its completion.
    auto* stale = &slots.at(1).request();
    (void)slots.begin(1, UBLK_IO_OP_READ, 512);
    stale->done(*stale);
    check(slots.duplicates() == 2 && slots.running() == 2 && slots.take().empty(), "a stale `done` is ignored");
    lab::tag_slots::finish(again, {});
    lab::tag_slots::finish(slots.at(1), {});
    check(slots.take() == std::vector<unsigned>{3, 1}, "refetched tags complete");
}

void native_tag_service()
{
    native_rig rig({raid_layout::raid5, 3});
    stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
    array.create_volume("v", 1);
    const auto zone = array.report_volume("v").front();
    const auto zone_sectors = zone.length * (array.block_size() / 512);
    constexpr unsigned depth = 8;
    fake_queue queue(depth);
    auto view = array.open_view("v");
    lab::native_tags tags(array, *view, "v", {array.block_size(), zone_sectors, 16}, depth);
    auto drain = [&]
    {
        std::map<unsigned, lab::tag_result> out;
        for (int i = 0; i < 1000; ++i)
        {
            const bool busy = tags.poll(true);
            for (const auto& c : tags.take(queue.fd))
            {
                check(!out.contains(c.tag), "each tag completes once");
                out[c.tag] = c;
            }
            if (!busy)
            {
                break;
            }
        }
        check(tags.running() == 0, "nothing is left in flight");
        return out;
    };
    // FUA writes stay in flight past start(): their commit runs when the queue thread polls. A report
    // started after them completes at once, ahead of them.
    const byte_buffer first(1024, 11);
    const byte_buffer second(1024, 12);
    queue.set(0, UBLK_IO_OP_WRITE, 0, 2, true);
    queue.fill(0, first);
    tags.start(queue.fd, 0, queue.descriptors[0]);
    queue.set(1, UBLK_IO_OP_WRITE, 2, 2, true);
    queue.fill(1, second);
    tags.start(queue.fd, 1, queue.descriptors[1]);
    queue.set(2, UBLK_IO_OP_REPORT_ZONES, 0, 0).nr_zones = 4;
    tags.start(queue.fd, 2, queue.descriptors[2]);
    const auto early = tags.take(queue.fd);
    auto completed = [&](unsigned tag)
    { return std::ranges::any_of(early, [&](const auto& c) { return c.tag == tag; }); };
    const bool in_flight = tags.running() != 0 && !completed(1);
    check(completed(2), "a report completes within start()");
    auto written = drain();
    for (const auto& c : early)
    {
        written[c.tag] = c;
    }
    check(written.size() == 3 && written[0].result == 1024 && written[1].result == 1024, "both FUA writes complete");
    check(std::cmp_equal(written[2].result, sizeof(blk_zone)), "the report lists the volume's one zone");
    if constexpr (!per_request_durability)
    {
        check(in_flight, "a FUA write is still in flight after a later request completed");
    }
    // An append returns where it went; a read copies its data to Linux; FLUSH completes.
    const byte_buffer third(1024, 13);
    queue.set(3, UBLK_IO_OP_ZONE_APPEND, 0, 2);
    queue.fill(3, third);
    tags.start(queue.fd, 3, queue.descriptors[3]);
    queue.set(4, UBLK_IO_OP_FLUSH, 0, 0);
    tags.start(queue.fd, 4, queue.descriptors[4]);
    auto appended = drain();
    check(appended[3].result == 1024 && appended[3].append == 4, "an append reports its sector");
    check(appended[4].result == 0, "FLUSH completes");
    queue.set(5, UBLK_IO_OP_READ, 0, 6);
    tags.start(queue.fd, 5, queue.descriptors[5]);
    auto read = drain();
    byte_buffer expected = first;
    expected.insert(expected.end(), second.begin(), second.end());
    expected.insert(expected.end(), third.begin(), third.end());
    check(read[5].result == 3072 && queue.window(5, 3072) == expected, "a read returns every completed write");
    // Invalid and unsupported requests fail on their own, without reaching the array.
    queue.set(6, UBLK_IO_OP_WRITE, 2, 0);
    tags.start(queue.fd, 6, queue.descriptors[6]);
    queue.set(7, UBLK_IO_OP_DISCARD, 0, 2);
    tags.start(queue.fd, 7, queue.descriptors[7]);
    auto refused = drain();
    check(refused[6].result == -EINVAL && refused[7].result == -EOPNOTSUPP, "bad requests fail alone");
    queue.set(0, UBLK_IO_OP_READ, 0, 64);
    tags.start(queue.fd, 0, queue.descriptors[0]);
    check(drain()[0].result == -EINVAL && !tags.failed(), "an oversized request fails alone");
    // Linux's payload window is short (beyond the fake device's end): that write fails alone, with EIO.
    queue.set(7, UBLK_IO_OP_WRITE, 6, 2);
    tags.start(queue.fd, 7, queue.descriptors[7]);
    check(drain()[7].result == -EIO && !tags.failed(), "an incomplete payload fails its write alone");
    // A zone command and RESET_ALL.
    queue.set(1, UBLK_IO_OP_ZONE_FINISH, 0, static_cast<std::uint32_t>(zone_sectors));
    tags.start(queue.fd, 1, queue.descriptors[1]);
    check(drain()[1].result == 0 && array.report_volume("v").front().state == zone_state::full, "a zone finishes");
    queue.set(2, UBLK_IO_OP_ZONE_RESET_ALL, 0, 0);
    tags.start(queue.fd, 2, queue.descriptors[2]);
    check(drain()[2].result == 0 && array.report_volume("v").front().wp == zone.start, "RESET_ALL empties the volume");
    // Poison (2.7): a failed commit fails the request that waits for it (the FLUSH, or in the D8 build the
    // write itself); every later request fails with EIO, and the device must fail.
    auto fault = [&]
    { rig.metadata.scheduler->plan = fault_plan{rig.metadata.scheduler->events, fault_kind::io_error, 0}; };
    if constexpr (per_request_durability)
    {
        fault();
    }
    queue.set(3, UBLK_IO_OP_WRITE, 0, 2);
    queue.fill(3, first);
    tags.start(queue.fd, 3, queue.descriptors[3]);
    check(drain()[3].result == (per_request_durability ? -EIO : 1024), "a write fails only if it commits");
    fault();
    queue.set(4, UBLK_IO_OP_FLUSH, 0, 0);
    tags.start(queue.fd, 4, queue.descriptors[4]);
    check(drain()[4].result == -EIO, "a failed commit fails the FLUSH, and a poisoned array every FLUSH");
    rig.metadata.scheduler->plan.reset();
    check(array.poisoned() && tags.failed(), "the poisoned array fails the device");
    queue.set(5, UBLK_IO_OP_WRITE, 2, 2);
    queue.fill(5, second);
    tags.start(queue.fd, 5, queue.descriptors[5]);
    queue.set(6, UBLK_IO_OP_READ, 0, 2);
    tags.start(queue.fd, 6, queue.descriptors[6]);
    queue.set(7, UBLK_IO_OP_FLUSH, 0, 0);
    tags.start(queue.fd, 7, queue.descriptors[7]);
    auto poisoned = drain();
    check(
        poisoned[5].result == -EIO && poisoned[6].result == -EIO && poisoned[7].result == -EIO,
        "after a poison every write, read and FLUSH fails with EIO"
    );
    tags.quiesce();
    check(tags.slots().duplicates() == 0, "no tag completed twice");
}

// A fault while FUA writes are in flight: the commit fails, every request still running completes with
// EIO, the array is poisoned and the device must fail. With a power cut the completion path throws: the
// service is broken, and the device must fail too.
void native_inflight_faults()
{
    for (const auto kind : {fault_kind::io_error, fault_kind::crash_before})
    {
        native_rig rig({raid_layout::raid5, 3});
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
        array.create_volume("v", 1);
        const auto zone_sectors = array.report_volume("v").front().length * (array.block_size() / 512);
        constexpr unsigned depth = 4;
        fake_queue queue(depth);
        auto view = array.open_view("v");
        lab::native_tags tags(array, *view, "v", {array.block_size(), zone_sectors, 16}, depth);
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            queue.set(tag, UBLK_IO_OP_WRITE, tag * 2ULL, 2, true);
            queue.fill(tag, byte_buffer(1024, static_cast<std::uint8_t>(tag + 1)));
        }
        rig.metadata.scheduler->plan = fault_plan{rig.metadata.scheduler->events + 8, kind, 0};
        std::map<unsigned, int> results;
        unsigned running = 0;
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            tags.start(queue.fd, tag, queue.descriptors[tag]);
            running = std::max(running, tags.running());
        }
        for (int i = 0; i < 100; ++i)
        {
            const bool busy = tags.poll(true);
            for (const auto& c : tags.take(queue.fd))
            {
                check(results.emplace(c.tag, c.result).second, "a tag completes once despite the fault");
            }
            if (!busy)
            {
                break;
            }
        }
        rig.metadata.scheduler->plan.reset();
        if (kind == fault_kind::io_error)
        {
            check(
                std::ranges::any_of(results, [](const auto& r) { return r.second == -EIO; }) && array.poisoned(),
                "a failed commit fails the FUA writes waiting for it, and poisons"
            );
            if constexpr (!per_request_durability)
            {
                check(running >= 1, "a FUA write was in flight at the fault");
            }
        }
        check(
            results.size() == depth && tags.running() == 0,
            "every request completes, failed if the fault abandoned it: no slot is left running"
        );
        check(tags.failed(), "a fault under in-flight writes fails the device");
        tags.quiesce();
        check(tags.slots().duplicates() == 0, "no tag completed twice");
    }
}
} // namespace

void native_ublk_zone_limits()
{
    auto exercise = [](std::uint32_t limit, std::uint32_t reserved, bool rebuild, std::uint32_t expected)
    {
        const physical_geometry geometry{512, 32, 28, limit, limit};
        const auto count = expected + reserved + 1;
        native_rig source({raid_layout::mirror, 2});
        for (auto& media : source.media)
        {
            media = std::make_shared<zoned_media_image>(media->data->identity, geometry, count + 2);
        }
        source.restart();
        {
            stripe_array created(source.metadata.create(), source.devices, count, 1024);
            created.create_volume("data", count - reserved);
            if (reserved)
            {
                created.create_volume("metadata", reserved);
            }
            created.close();
        }
        native_replacement_rig rig(source);
        stripe_array array(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
        if (rebuild)
        {
            array.begin_replacement(rig.replacements);
            for (unsigned i = 0; !array.writable(); ++i)
            {
                check(i < 100 && !array.step_rebuild(1_MiB), "enroll before checking the rebuilding export");
            }
        }
        const auto zones = array.report_volume("data");
        const auto params = lab::native_zone_parameters(array, geometry, zones, reserved, 2048);
        check(
            params.max_open_zones == expected && params.max_active_zones == expected
                && params.max_zone_append_sectors == 2048,
            "native ublk exports its share of both logical caps"
        );
        const auto small = lab::native_zone_parameters(array, geometry, std::span(zones).first(1), reserved, 2048);
        check(small.max_open_zones == 1 && small.max_active_zones == 1, "a small volume fits the kernel bounds");
        const auto finite = [&](auto subset)
        { return lab::native_zone_parameters(array, geometry, subset, reserved, 2048, true); };
        rejects([&] { (void)finite(std::span(zones).first(1)); });
        const auto bounded = finite(std::span(zones).first(2));
        check(bounded.max_open_zones == 1 && bounded.max_active_zones == 1, "keep both limits below the zone count");
        const auto unchanged = finite(std::span(zones));
        check(
            unchanged.max_open_zones == expected && unchanged.max_active_zones == expected,
            "the workaround preserves a tighter budget, including during rebuild"
        );
        rejects([&] { (void)lab::native_zone_parameters(array, geometry, zones, reserved + expected, 2048); });
        rejects([&] { (void)lab::native_zone_parameters(array, geometry, zones, UINT32_MAX, 2048); });
        for (std::uint32_t i = 0; i < reserved; ++i)
        {
            array.manage_volume("metadata", i, zone_op::open);
        }
        if (reserved)
        {
            array.append_volume("metadata", 0, byte_buffer(512));
            array.manage_volume("metadata", 0, zone_op::close);
            const auto single = lab::native_zone_parameters(array, geometry, zones, 0, 2048);
            check(
                single.max_active_zones == expected && single.max_open_zones == expected,
                "a standalone export accounts for a closed sibling zone"
            );
            array.manage_volume("metadata", 0, zone_op::open);
        }
        for (std::uint32_t i = 0; i < params.max_open_zones; ++i)
        {
            array.manage_volume("data", i, zone_op::open);
        }
        rejects([&] { array.manage_volume("data", expected, zone_op::open); });
        check(array.writable(), "the first admission past the exported budget leaves the array usable");
        if (expected >= 2 && !rebuild)
        {
            array.append_volume("data", 0, byte_buffer(512));
            array.manage_volume("data", 0, zone_op::close);
            const auto busy = array.report_volume("data");
            rejects([&] { (void)finite(std::span(busy).first(2)); });
        }
    };
    exercise(8, 0, false, 6);
    exercise(128, 0, false, 125);
    exercise(0, 0, false, 128);
    exercise(8, 2, false, 4);
    exercise(0, 3, false, 125);
    exercise(4, 1, true, 1);
    exercise(8, 2, true, 4);
    // A valid v8 descriptor can choose lower caps than today's creation defaults.
    const stripe_journal_layout layout{.logical_max_open = 3, .logical_max_active = 5};
    const auto custom = lab::export_zone_budget({512, 32, 28, 128, 128}, layout, false, {1, 1});
    check(custom.max_open == 2 && custom.max_active == 4, "preserve asymmetric persisted limits");
}

void native_ublk_tags()
{
    slot_state_machine();
    native_tag_service();
    native_inflight_faults();
}
} // namespace tau::shora::test
