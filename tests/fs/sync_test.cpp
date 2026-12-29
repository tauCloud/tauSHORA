#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
constexpr auto volume = "files";
constexpr auto unit = 16_KiB;
constexpr physical_geometry geometry{4096, 1024, 1024, 0, 0};

// Exercise the mounted file adapter and its threaded queues. Count a
// range write or its conservative fsync fallback as one persistence point.
void scheduled_files()
{
    temp_directory scratch;
    std::array<std::string, 4> paths;
    for (unsigned i = 0; i < paths.size(); ++i)
    {
        paths[i] = (scratch.path / std::to_string(i)).string();
        file_zoned_device::create(paths[i], geometry, 12);
    }
    const auto disks = open_zoned_files(paths, true, true);
    auto barriers = [&]
    {
        std::uint64_t count = 0;
        for (const auto& member : disks.data)
        {
            const auto& file = static_cast<const file_zoned_device&>(*member);
            count += file.range_writes() + file.flush_count();
        }
        return count;
    };
    array_options options;
    options.format_version = 9;
    options.checkpoint_page_target = 8;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    auto store = checkpoint_store::create(disks.metadata, {raid_layout::raid10, 4}, "sync");
    stripe_array array(std::move(store), disks.data, 8, 64_KiB, false, options);
    array.create_volume(volume, 8);
    shora_fs fs(array, volume, shora_fs::mode::format, 512, 3);
    for (unsigned i = 0; i < 128; ++i)
    {
        fs.create("entry-" + std::to_string(i));
    }
    const auto ino = fs.create("large").ino;
    const auto prior = array.concurrency_stats().full_checkpoints;
    fs.write(ino, 0, byte_buffer(array.stripe_bytes(), 1));
    fs.sync();
    check(array.concurrency_stats().full_checkpoints == prior + 1, "checkpoint with file-backed stripe");
    const auto before = barriers();
    fs.write(ino, array.stripe_bytes(), byte_buffer(4_KiB, 2));
    fs.sync();
    check(barriers() - before == 2, "file-backed tail needs only the mirror pair");
}

auto timed_members(v9_rig& rig)
{
    auto model = std::make_shared<timing_model>(rig.metadata.config.members);
    for (unsigned i = 0; i < model->members(); ++i)
    {
        auto disk = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
        rig.metadata.devices[i] = disk.metadata;
        rig.devices[i] = disk.data;
    }
    return model;
}

// The same file crosses a checkpoint, a tail-only commit and a new seal.
// Each append is a single edit. No later sync may repair a missing barrier.
struct sequence
{
    std::array<std::size_t, 4> ends;
    byte_buffer expected;
    unsigned ack = 0;

    explicit sequence(std::size_t stripe)
        : ends{0, stripe, stripe + 4_KiB, stripe * 2}
        , expected(stripe * 2)
    {
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            expected[i] = static_cast<std::uint8_t>(1 + i / 4_KiB);
        }
    }

    void step(shora_fs& fs, std::uint64_t ino)
    {
        const auto offset = ends.at(ack);
        fs.write(ino, offset, std::span(expected).subspan(offset, ends.at(ack + 1) - offset));
        fs.sync();
        ++ack;
    }

    void verify(v9_rig& image) const
    {
        auto a = image.open(false);
        shora_fs cold(*a, volume, shora_fs::mode::check);
        const auto saved = cold.lookup("log");
        check(
            saved && saved->size >= ends.at(ack) && saved->size <= ends.at(std::min(ack + 1, 3U)),
            "lost sync or exposed a later append"
        );
        check(
            std::ranges::find(ends, saved->size) != ends.end()
                && std::ranges::equal(cold.read(saved->ino, 0, saved->size), std::span(expected).first(saved->size)),
            "partial or corrupt append after sync"
        );
    }
};

v9_rig seed(raid_layout layout, unsigned version = 3)
{
    v9_rig base({layout, 4}, 12, 32_MiB, geometry);
    array_options options;
    options.journal_bytes = 4_MiB;
    auto a = base.create(8, unit, options);
    a->create_volume(volume, 8);
    shora_fs fs(*a, volume, shora_fs::mode::format, 384, version);
    fs.create("log");
    fs.sync();
    return base;
}

void shared_sync(const v9_rig& base)
{
    v9_rig live(base);
    const auto model = timed_members(live);
    auto a = live.open();
    shora_fs fs(*a, volume, shora_fs::mode::mount);
    fs.enable_staging(
        std::make_shared<memory_device>(
            std::make_shared<media_image>("stage", 128_KiB),
            std::make_shared<simulation_scheduler>()
        )
    );
    const auto first = fs.create("first").ino;
    const auto second = fs.create("second").ino;
    const auto log = fs.lookup("log").value().ino;
    fs.sync();
    const auto replicas = base.metadata.config.parity() + 1;
    auto before = model->totals();
    for (auto ino : {first, second, log})
    {
        fs.write(ino, 0, byte_buffer(4_KiB, 1));
    }
    fs.sync();
    fs.sync();
    fs.sync();
    const auto grouped = model->totals() - before;
    check(grouped.fua_writes == replicas && grouped.commands == replicas, "three files share one tail commit");

    before = model->totals();
    fs.rename("first", "saved");
    fs.sync();
    check((model->totals() - before).fua_writes == replicas, "directory sync after rename needs a new commit");
    fs.write(first, 0, byte_buffer(4_KiB, 2));
    fs.write(second, 0, byte_buffer(4_KiB, 3));
    check(fs.staging_stats().dirty == 8_KiB, "expected two dirty files");
    fs.sync();
    auto cut = live.fork(power_cut_policy::drop_all);
    auto recovered = cut.open(false);
    shora_fs cold(*recovered, volume, shora_fs::mode::check);
    check(
        !cold.lookup("first") && cold.lookup("saved").value().ino == first
            && cold.read(first, 0, 4_KiB) == byte_buffer(4_KiB, 2)
            && cold.read(second, 0, 4_KiB) == byte_buffer(4_KiB, 3)
            && cold.read(log, 0, 4_KiB) == byte_buffer(4_KiB, 1),
        "sync must cover every earlier staged file"
    );
}

void create_burst(unsigned version, bool large)
{
    const unsigned count = large ? 20000 : 256;
    const auto size = large ? 4_KiB : 16_KiB;
    const auto stripes = count * size / 128_KiB;
    const physical_geometry bigger{4096, 4096, 4096, 0, 0};
    v9_rig rig({raid_layout::raid10, 4}, 12, large ? 128_MiB : 32_MiB, large ? bigger : geometry);
    const auto model = timed_members(rig);
    array_options options;
    if (large)
    {
        options.commit_hard_bytes = 8_MiB;
    }
    auto a = rig.create(8, 64_KiB, options);
    a->create_volume(volume, 8);
    shora_fs fs(*a, volume, shora_fs::mode::format, large ? 8192 : 384, version);
    const auto before = model->totals();
    for (unsigned i = 0; i < count; ++i)
    {
        const auto ino = fs.create("file" + std::to_string(i)).ino;
        fs.write(ino, 0, byte_buffer(size, i));
    }
    const auto io = model->totals() - before;
    check(a->concurrency_stats().inline_tails == count - stripes, "queued a resident tail extension");
    check(io.data_writes == stripes * 4 && !io.metadata_writes && !io.flushes, "sealed tails forced early publication");
    const auto prior = a->concurrency_stats().journal_transactions;
    fs.sync();
    check(a->concurrency_stats().journal_transactions == prior + 1, "expected one shared journal commit");
    auto image = rig.fork(power_cut_policy::drop_all);
    auto recovered = image.open(false);
    shora_fs cold(*recovered, volume, shora_fs::mode::check);
    for (unsigned i = 0; i < count; ++i)
    {
        const auto file = cold.lookup("file" + std::to_string(i)).value();
        check(cold.read(file.ino, 0, size) == byte_buffer(size, i), "lost file after shared sync");
    }
}

// Two 32 KiB stripes followed by an 8 KiB tail. The first seal
// consumes its patch. The next tail crosses the budget at 24 KiB,
// forcing a commit after CREATE 7 and before WRITE 7.
std::size_t create_cuts(const v9_rig& base, std::optional<fault_plan> fault)
{
    constexpr std::array sizes{16_KiB, 16_KiB, 4_KiB, 4_KiB, 8_KiB, 8_KiB, 8_KiB, 4_KiB, 4_KiB};
    v9_rig live(base);
    array_options options;
    // Six files with three slots each, one empty with two slots,
    // four shard checksums and the live patch reach the limit exactly.
    options.commit_hard_bytes = 24_KiB + 4 * sizeof(std::uint32_t) + 40 * journal_format::index_change_bytes;
    auto a = live.open(true, options);
    shora_fs fs(*a, volume, shora_fs::mode::mount);
    auto& scheduler = *live.metadata.scheduler;
    const auto start = scheduler.events;
    if (fault)
    {
        scheduler.plan = *fault;
        scheduler.plan->event += start;
    }
    std::size_t issued = 0;
    std::size_t durable = 0;
    try
    {
        for (unsigned i = 0; i < sizes.size(); ++i)
        {
            const auto ino = fs.create("f" + std::to_string(i)).ino;
            const byte_buffer bytes(sizes[i], i + 1);
            issued = 2 * i + 2;
            fs.write(ino, 0, bytes);
            if (i == 6)
            {
                durable = 13;
            }
            check(fs.read(ino, 0, bytes.size()) == bytes, "first write not visible");
            check(a->concurrency_stats().budget_waits == (i >= 6 ? 1U : 0U), "wrong pending patch charge");
        }
        fs.sync();
        durable = issued;
        check(!fault, "missed create fault");
    }
    catch (const power_cut_event&)
    {
        check(fault && fault->fault != fault_kind::io_error, "unexpected create cut");
    }
    catch (const error& e)
    {
        if (!fault || fault->fault != fault_kind::io_error || e.code != errc::io)
        {
            throw;
        }
        check(a->poisoned(), "failed publication did not poison array");
        rejects([&] { fs.sync(); });
    }
    for (auto policy :
         {power_cut_policy::drop_all,
          power_cut_policy::persist_all,
          power_cut_policy::prefix,
          power_cut_policy::random_subset})
    {
        auto image = live.fork(policy, start + issued);
        auto recovered = image.open(false);
        shora_fs cold(*recovered, volume, shora_fs::mode::check);
        check(cold.lookup("log").has_value(), "lost seeded file");
        const auto files = cold.entry_count() - 1;
        const auto prefix = files == 7 ? 13U : files * 2;
        check(
            (!prefix || prefix == 13 || prefix == 18) && durable <= prefix && prefix <= issued,
            "unexpected create prefix"
        );
        for (unsigned i = 0; i < files; ++i)
        {
            const auto file = cold.lookup("f" + std::to_string(i)).value();
            const auto size = 2 * i + 2 <= prefix ? sizes.at(i) : 0;
            check(
                file.size == size && cold.read(file.ino, 0, sizes.at(i)) == byte_buffer(size, i + 1),
                "torn or reordered first write"
            );
        }
    }
    return scheduler.events - start;
}

void check_barrier(const member_io_counters& delta, unsigned step, unsigned replicas)
{
    if (!step)
    {
        check(
            delta.data_writes == 4 && delta.flushes == 8 && delta.dirty_flushes == 8 && !delta.fua_writes,
            "checkpoint must flush data with pages and persist the certificate"
        );
        return;
    }
    check(delta.fua_writes == replicas && delta.metadata_writes == replicas, "one FUA per journal replica");
    if (step == 1)
    {
        check(!delta.data_writes && !delta.flushes, "tail re-flushed data covered by the checkpoint");
    }
    else
    {
        check(
            delta.data_writes == 4 && delta.flushes == 4 && delta.dirty_flushes == 4,
            "new stripe needs every data barrier"
        );
    }
}

std::size_t exercise(const v9_rig& base, std::optional<fault_plan> fault, bool shared)
{
    v9_rig live(base);
    const auto model = shared ? timed_members(live) : nullptr;
    sequence writes(base.metadata.config.data_members() * unit);
    array_options options;
    options.schedule_reclamation = true;
    options.test_hook = [&](const char* point, std::uint64_t)
    { return !writes.ack && std::string_view(point) == "checkpoint.near"; };
    auto a = live.open(true, options);
    shora_fs fs(*a, volume, shora_fs::mode::mount);
    const auto ino = fs.lookup("log").value().ino;
    auto& scheduler = *live.metadata.scheduler;
    const auto start = scheduler.events;
    if (fault)
    {
        scheduler.plan = *fault;
        scheduler.plan->event += start;
    }
    try
    {
        const auto prior = a->concurrency_stats();
        for (unsigned i = 0; i < 3; ++i)
        {
            const auto before = model ? model->totals() : member_io_counters{};
            writes.step(fs, ino);
            if (fault)
            {
                continue;
            }
            check(
                a->concurrency_stats().full_checkpoints == prior.full_checkpoints + 1,
                "only the first sync checkpoints"
            );
            if (model)
            {
                check_barrier(model->totals() - before, i, base.metadata.config.parity() + 1);
                const auto commands = model->totals().commands;
                fs.sync();
                check(model->totals().commands == commands, "clean directory sync issued I/O");
            }
            auto cut = live.fork(power_cut_policy::drop_all);
            writes.verify(cut);
        }
        check(!fault, "missed sync fault");
    }
    catch (const power_cut_event&)
    {
        check(fault && fault->fault != fault_kind::io_error, "unexpected power cut");
    }
    catch (const error& e)
    {
        if (!fault || fault->fault != fault_kind::io_error || e.code != errc::io)
        {
            throw;
        }
        check(a->poisoned(), "failed sync did not poison array");
        rejects([&] { fs.sync(); });
    }
    if (fault)
    {
        for (auto policy :
             {power_cut_policy::drop_all,
              power_cut_policy::persist_all,
              power_cut_policy::prefix,
              power_cut_policy::random_subset})
        {
            auto cut = live.fork(policy, fault->event + 17);
            writes.verify(cut);
            cut.restart({static_cast<unsigned>(fault->event % 4)});
            writes.verify(cut);
        }
    }
    return scheduler.events - start;
}
} // namespace

void shorafs_sync_tests()
{
    if constexpr (!per_request_durability)
    {
        for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
        {
            const auto base = seed(layout);
            exercise(base, {}, true);
            exercise(base, {}, false); // independent metadata and data caches
            shared_sync(base);
        }
        scheduled_files();
        for (auto version : {3U, 4U})
        {
            create_burst(version, false);
            create_burst(version, true);
        }
    }
}

void shorafs_sync_cuts()
{
    if constexpr (!per_request_durability)
    {
        const auto base = seed(raid_layout::raid10);
        const auto sites = exercise(base, {}, true);
        const auto history = seed(raid_layout::raid10, 4);
        const auto creates = create_cuts(base, {});
        const auto versioned = create_cuts(history, {});
        check(sites && creates && versioned, "empty sync trace");
        for (auto kind :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t event = 0; event < sites; ++event)
            {
                exercise(base, fault_plan{event, kind, 511}, true);
            }
            for (std::size_t event = 0; event < creates; ++event)
            {
                create_cuts(base, fault_plan{event, kind, 511});
            }
            for (std::size_t event = 0; event < versioned; ++event)
            {
                create_cuts(history, fault_plan{event, kind, 511});
            }
        }
        std::cout << "  " << creates + versioned << " small-file sites x 5 faults x 4 cache outcomes\n";
        std::cout << "  " << sites << " sync sites x 5 faults x 4 cache outcomes, healthy and degraded\n";
    }
}
} // namespace tau::shora::test
