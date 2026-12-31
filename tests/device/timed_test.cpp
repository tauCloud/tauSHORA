// Timing model and exact I/O counters of timed devices (RFC 0023 10.4, S1-3).
#include <tau/shora/device/timed_device.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <array>

namespace tau::shora::test
{
namespace
{
using command = timing_model::command;

struct timed_disks
{
    std::shared_ptr<timing_model> model;
    std::vector<std::shared_ptr<memory_device>> metadata_cache;
    std::vector<timed_member> members;

    timed_disks(std::uint32_t count, std::size_t metadata_bytes, std::uint32_t zones)
        : model(std::make_shared<timing_model>(count))
    {
        auto scheduler = std::make_shared<simulation_scheduler>();
        for (std::uint32_t i = 0; i < count; ++i)
        {
            auto id = "disk-" + std::to_string(i);
            metadata_cache.push_back(
                std::make_shared<memory_device>(std::make_shared<media_image>(id, metadata_bytes), scheduler)
            );
            members.push_back(make_timed_member(
                model,
                i,
                metadata_cache.back(),
                std::make_shared<memory_zoned_device>(
                    std::make_shared<zoned_media_image>(id, physical_geometry{512, 32, 28, 2, 4}, zones),
                    scheduler
                )
            ));
        }
    }

    std::vector<std::shared_ptr<storage_device>> metadata() const
    {
        std::vector<std::shared_ptr<storage_device>> out;
        out.reserve(members.size());
        for (const auto& m : members)
        {
            out.push_back(m.metadata);
        }
        return out;
    }

    std::vector<std::shared_ptr<zoned_device>> data() const
    {
        std::vector<std::shared_ptr<zoned_device>> out;
        out.reserve(members.size());
        for (const auto& m : members)
        {
            out.push_back(m.data);
        }
        return out;
    }
};

struct smoke_result
{
    std::vector<member_io_counters> counters;
    std::uint64_t virtual_ns = 0, checkpoints = 0;
};

bool same_counters(const member_io_counters& a, const member_io_counters& b)
{
    return a.commands == b.commands && a.reads == b.reads && a.read_bytes == b.read_bytes
           && a.metadata_writes == b.metadata_writes && a.metadata_write_bytes == b.metadata_write_bytes
           && a.data_writes == b.data_writes && a.data_write_bytes == b.data_write_bytes && a.fua_writes == b.fua_writes
           && a.flushes == b.flushes && a.dirty_flushes == b.dirty_flushes && a.zone_commands == b.zone_commands
           && a.engine_zone_report_calls == b.engine_zone_report_calls && a.drive_zone_reports == b.drive_zone_reports
           && a.readback_seeks == b.readback_seeks && a.other_seeks == b.other_seeks && a.busy_ns == b.busy_ns;
}

// Sub-stripe and multi-stripe appends on a RAID5 array over timed members.
smoke_result native_smoke_run()
{
    timed_disks disks(3, checkpoint_store::media_size + 12_MiB, 4);
    stripe_array
        array(checkpoint_store::create(disks.metadata(), {raid_layout::raid5, 3}, "model"), disks.data(), 2, 1024);
    array.create_volume("data", 2);
    auto lease = array.acquire_volume("data");
    const auto before = disks.model->counters();
    const auto start = disks.model->sync();
    const auto sequence = array.checkpoint_sequence();
    byte_buffer expected;
    for (std::uint8_t i = 1; i <= 4; ++i)
    {
        const byte_buffer bytes(i % 2 ? 512 : 4096, i);
        check(
            array.append_volume("data", 0, bytes, lease) == expected.size() / 512,
            "timed appends land at the write pointer"
        );
        expected.insert(expected.end(), bytes.begin(), bytes.end());
    }
    // Requests complete before they commit (RFC 0023 S1-8a); a first band commits with them (S1-12a).
    check(
        array.checkpoint_sequence() == sequence + (per_request_durability ? 4 : 0),
        "appends do not commit (D8: each does, once)"
    );
    array.flush();
    smoke_result out;
    out.virtual_ns = disks.model->sync() - start;
    out.checkpoints = array.checkpoint_sequence() - sequence;
    const auto after = disks.model->counters();
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        out.counters.push_back(after[i] - before[i]);
    }
    check(
        array.read_volume("data", 0, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
        "timed members return the written data"
    );
    return out;
}
} // namespace

void timed_device_tests()
{
    {
        timing_parameters distinct{.rotation_ns = 8'333'333, .zone_management_ns = 8'333'333, .flush_ns = 14'000'000};
        timing_model drive(1, distinct);
        drive.issue(0, timing_model::command::write_fua);
        drive.issue(0, timing_model::command::flush);
        drive.issue(0, timing_model::command::zone_management);
        check(
            drive.sync() == 3 * distinct.command_ns + 2 * distinct.rotation_ns + distinct.flush_ns,
            "flush, FUA and zone service costs merged"
        );
    }
    const timing_parameters p;
    const auto transfer = [&](std::uint64_t bytes)
    { return (bytes * 1'000'000'000ULL + p.transfer_bytes_per_second - 1) / p.transfer_bytes_per_second; };
    timed_disks disks(2, 64_KiB, 4);
    auto& model = *disks.model;
    auto& m0 = disks.members[0];
    auto& m1 = disks.members[1];
    check(model.sync() == 0, "the virtual clock starts at zero");

    // A cached write at the head position: one command and the transfer, no seek.
    m0.metadata->write(0, byte_buffer(4096, 1));
    auto t = model.sync();
    check(t == p.command_ns + transfer(4096), "a sequential write costs the command and the transfer");
    check(disks.metadata_cache[0]->unpersisted().size() == 1, "the write stays in the simulated cache");

    // A flush through the data view drains the metadata view: one flush domain per member.
    check(m0.metadata->flush_domain() == m0.data->flush_domain(), "both views of a member share a flush domain");
    check(m0.metadata->flush_domain() != m1.metadata->flush_domain(), "members have distinct flush domains");
    m0.data->flush();
    check(model.sync() == t + p.command_ns + p.rotation_ns, "a flush with dirty data costs a rotation");
    check(disks.metadata_cache[0]->unpersisted().empty(), "a flush on either view drains both");
    t = model.sync();
    m0.metadata->flush();
    check(model.sync() == t + p.command_ns, "a clean flush costs only the command");

    // Switching from CMR to SMR seeks; continuing at the head does not.
    t = model.sync();
    m0.data->write(0, byte_buffer(512, 2));
    m0.data->write(512, byte_buffer(512, 3));
    check(
        model.sync() == t + 2 * (p.command_ns + transfer(512)) + p.seek_ns,
        "a CMR to SMR switch seeks once, then the zone is sequential"
    );

    // Increasing member order overlaps; a lower member index waits for the phase.
    t = model.sync();
    m0.metadata->write(8192, byte_buffer(4096, 4));
    m1.metadata->write(8192, byte_buffer(4096, 4));
    const auto one = p.command_ns + p.seek_ns + transfer(4096);
    check(model.sync() == t + one, "commands on members in increasing order overlap");
    t = model.sync();
    m1.metadata->write(16384, byte_buffer(4096, 5));
    m0.metadata->write(16384, byte_buffer(4096, 5));
    check(model.sync() == t + 2 * one, "a lower member index starts a new phase");

    // FUA pays a rotation and leaves the cache state alone; write_durable flushes.
    m0.metadata->flush();
    t = model.sync();
    m0.metadata->write_fua(20480, byte_buffer(4096, 6));
    check(model.sync() == t + p.command_ns + transfer(4096) + p.rotation_ns, "a FUA write costs a rotation");
    t = model.sync();
    m0.metadata->flush();
    check(model.sync() == t + p.command_ns, "a FUA write leaves no dirty data");
    t = model.sync();
    m0.metadata->write_durable(24576, byte_buffer(4096, 7));
    check(
        model.sync() == t + 2 * p.command_ns + transfer(4096) + p.rotation_ns,
        "a durable write is a write and a dirty flush"
    );

    // Zone reports: engine calls versus what the Linux adapter would send the drive.
    m0.data->manage_zone(1, zone_op::open);
    (void)m0.data->report_zones();
    (void)m0.data->report_zone(1);
    (void)m0.data->nonempty_zones();
    std::array<reclaim_observation, 2> inventory{};
    m0.data->merge_inventory(inventory, 1U << 9);
    check(inventory[1].present && inventory[1].open == (1U << 9), "open member in the reclaim inventory");
    const auto c = model.counters()[0];
    check(
        c.metadata_writes == 5 && c.metadata_write_bytes == 5 * 4096ULL && c.data_writes == 2
            && c.data_write_bytes == 1024 && c.fua_writes == 1 && c.reads == 0,
        "writes are counted per view"
    );
    check(c.flushes == 5 && c.dirty_flushes == 3, "flushes and dirty flushes are counted");
    check(
        c.zone_commands == 1 && c.engine_zone_report_calls == 4 && c.drive_zone_reports == 4,
        "a zone command adds two drive reports and inventory queries none"
    );
    check(c.commands == 17 && c.other_seeks == 3 && c.readback_seeks == 0, "commands and seeks are counted");
    check(
        model.counters()[1].commands == 2 && model.totals().commands == 19,
        "counters are per member and totals add up"
    );
    check(m0.metadata->read(0, 4096) == byte_buffer(4096, 1), "reads forward to the simulator");
    const auto r = model.counters()[0];
    check(r.reads == 1 && r.read_bytes == 4096 && r.readback_seeks == 1, "reading back a recent write is a readback");

    // A run is one write command after one hidden zone report, like the Linux adapter.
    const byte_buffer run(8192, 8);
    const auto before = model.counters()[1];
    m1.data->write_run(0, run, true);
    m1.data->verify_run(0, run);
    const auto d = model.counters()[1] - before;
    check(
        d.data_writes == 1 && d.data_write_bytes == run.size() && d.drive_zone_reports == 1 && d.flushes == 1
            && d.reads == 1 && d.readback_seeks == 1 && d.commands == 4,
        "a durable run and its verification are single commands"
    );
    rejects([&] { m1.data->verify_run(0, byte_buffer(8192, 9)); });
    check(model.counters()[1].commands == before.commands + 4, "a failed command is not counted");
    rejects([&] { model.issue(2, command::flush); });
}

void native_model_smoke()
{
    const auto first = native_smoke_run();
    const auto second = native_smoke_run();
    check(first.virtual_ns == second.virtual_ns && first.virtual_ns > 0, "the model is deterministic");
    // The FLUSH commits the appends with their zone's first band (S1-12a). The D8 build commits each append,
    // with readback (2.5, 5.5), and the FLUSH then finds nothing.
    constexpr std::uint64_t commits = per_request_durability ? 4 : 1;
    check(first.checkpoints == commits, "four appends and a FLUSH are one commit");
    member_io_counters total;
    for (std::size_t i = 0; i < first.counters.size(); ++i)
    {
        check(same_counters(first.counters[i], second.counters[i]), "exact counters are deterministic");
        total += first.counters[i];
    }
    // Commits go through the journal (S1-7c): FUA groups, and the FLUSH's barrier flushes the stripes.
    check(total.fua_writes == 2 * commits && total.flushes > 0, "one journal transaction is two FUA writes on RAID5");
    // Verification is on read (RFC 0023 5.5): writing reads nothing back.
    check(
        total.data_writes > 0 && total.metadata_writes > 0 && (per_request_durability || total.reads == 0),
        "both views carry writes, and nothing is read back"
    );
}
} // namespace tau::shora::test
