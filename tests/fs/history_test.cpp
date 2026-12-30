#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/fs/write_log_fence.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <chrono>
#include <iostream>
#include <random>

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using gap = shora_fs::history_gap;
constexpr auto page = 4_KiB;
constexpr auto vol = "files";
constexpr auto index = "fs/files";

v9_rig fresh()
{
    return v9_rig({raid_layout::mirror, 2}, 12, 128_MiB, {4096, 1024, 1024, 0, 0});
}

auto format(v9_rig& rig)
{
    auto array = rig.create(8, 16_KiB);
    array->create_volume(vol, 8);
    return array;
}

void namespace_edits()
{
    auto rig = fresh();
    auto a = format(rig);
    const std::string name(255, 'x');
    const byte_buffer data(3 * page, 72);
    shora_fs::history_point first{};
    shora_fs::history_point second{};
    shora_fs::history_point hidden{};
    shora_fs::attributes original{};
    shora_fs::attributes root{};
    shora_fs::attributes parent{};
    {
        shora_fs fs(*a, vol, mode::format, 384, 4, shora_fs::history_options{128, 100});
        rejects([&] { fs.enable_append_batching(); });
        rejects([&] { fs.enable_append_batching(true); });
        rejects([&] { fs.enable_staging({}); });
        const auto left = fs.mkdir("left").ino;
        const auto right = fs.mkdir("right").ino;
        const auto ino = fs.create(name, left).ino;
        const auto victim = fs.create("z", right).ino;
        fs.write(ino, 0, data);
        fs.write(victim, page, byte_buffer(1, 3));
        fs.set_attributes(ino, {.uid = 11, .gid = 12, .mode = 0640, .atime_ns = 1, .mtime_ns = 2});
        root = fs.stat(1)->attrs;
        parent = fs.stat(left)->attrs;
        original = fs.stat(ino)->attrs;
        first = fs.sample(10);
        {
            // The call itself is the barrier, also for the edits before it.
            auto now = rig.fork(power_cut_policy::drop_all);
            auto cold = now.open(false);
            shora_fs sampled(*cold, vol, mode::check);
            check(
                sampled.list_points() == std::vector{first}
                    && sampled.open_point(first.id).read(ino, 0, SIZE_MAX) == data,
                "a returned point is durable"
            );
        }
        check(!fs.sample_if_due(150), "unchanged interval");
        fs.touch_access(ino);
        check(fs.stat(ino)->attrs != original && !fs.sample_if_due(109), "relatime and deadline");
        second = fs.sample_if_due(110).value();
        fs.exchange(ino, victim);
        fs.rename("left", "moved");
        fs.rename("z", name, right, left, true);
        check(fs.orphans() == std::vector<std::uint64_t>{victim}, "replaced file orphan");
        hidden = fs.sample(-1);
        fs.write(victim, page, byte_buffer(1, 42));
        fs.unlink(name, left, true);
        // A second inode under the same death would fail the next check.
        rejects([&] { fs.reclaim_batch(std::array{ino, victim}); });
        check(fs.orphans().size() == 2, "refused batch changed orphans");
        fs.reclaim(victim);
        fs.truncate(ino, page + 7);
        fs.reclaim(ino);
        fs.rmdir("moved");
        fs.create("left");
        fs.sync();
    }
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto checked = cut.open(false);
    rejects([&] { shora_fs fs(*checked, vol, mode::bounded_check); });
    const auto report = shora_fs::fsck(*checked, vol);
    check(report.clean() && report.points == 3 && report.undos == 3, "cold history check");
    shora_fs fs(*checked, vol, mode::check);
    check(
        fs.list_points() == std::vector{first, second, hidden} && fs.history_policy().period_ns == 100,
        "persisted policy and points"
    );
    rejects([&] { fs.sample(1); });
    const auto old = fs.open_point(first.id);
    check(old.lookup("/left/" + name)->ino == 4 && old.lookup("/right/z")->ino == 5, "recovered old names");
    check(
        old.lookup("/")->attrs == root && old.stat(2)->attrs == parent && old.stat(4)->attrs == original,
        "root, parent and file metadata"
    );
    check(
        old.list().size() == 2 && old.list(2).size() == 1 && old.read(4, 0, SIZE_MAX) == data,
        "historical directory and file"
    );
    check(
        fs.open_point(second.id).stat(4)->attrs.atime_ns != 1 && old.stat(4)->attrs.atime_ns == 1,
        "immutable timestamps"
    );
    check(old.read(5, page, 1) == byte_buffer{3} && !fs.open_point(hidden.id).stat(5), "orphan hidden after removal");
    check(fs.open_point(hidden.id).lookup("/moved/" + name)->ino == 4, "replaced name");
    rejects([&] { old.read(6, 0, 1); });
    rejects([&] { fs.open_point(0); });
}

void sparse()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 384, 4);
    const auto ino = fs.create("s").ino;
    fs.truncate(ino, 6 * page);
    auto hole = fs.open_point(fs.sample(10).id);
    fs.truncate(ino, 0);
    byte_buffer full(6 * page, 91);
    fs.write(ino, 0, full);
    auto before = fs.open_point(fs.sample(20).id);
    fs.punch_hole(ino, 73, 4 * page + 10);
    check(before.read(ino, 0, SIZE_MAX) == full, "two punch edges");
    std::ranges::fill(std::span(full).subspan(73, 4 * page + 10), 0);
    check(fs.read(ino, 0, SIZE_MAX) == full && fs.seek(ino, 0, shora_fs::seek_target::hole) == 73, "punch visibility");
    auto punched = fs.open_point(fs.sample(30).id);
    shora_fs::attribute_change update{};
    update.size = 65;
    update.mode = 0660;
    fs.set_attributes(ino, update);
    fs.truncate(ino, 6 * page);
    fs.write(ino, 2, byte_buffer{0});
    check(
        fs.seek(ino, 0, shora_fs::seek_target::hole) == 65 && fs.stat(ino)->attrs.mode == 0660,
        "clipped suffix became allocated"
    );
    fs.zero_range(ino, 0, 6 * page, true);
    check(hole.read(ino, 0, SIZE_MAX) == byte_buffer(6 * page) && !hole.stat(ino)->allocated, "sparse regrowth");
    check(punched.read(ino, 0, SIZE_MAX) == full && punched.stat(ino)->allocated == 3 * page, "lost punched version");
    fs.sync();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto cold = cut.open(false);
    check(shora_fs::fsck(*cold, vol).clean(), "sparse fsck");
}

void eviction()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 384, 4, shora_fs::history_options{5});
    const auto ino = fs.create("hot").ino;
    fs.write(ino, 0, byte_buffer(page, 1));
    const auto first = fs.open_point(fs.sample(1).id);
    auto second = fs.sample(2);
    for (unsigned i = 0; i < 50; ++i)
    {
        fs.write(ino, 0, byte_buffer(page, 2));
    }
    check(fs.stats().history_slots == 5 && fs.stats().reclaimable_history == page, "hot write coalescing");
    const auto last = fs.sample(3);
    rejects([&] { first.stat(ino); });
    check(fs.open_point(second.id).read(ino, 0, page) == byte_buffer(page, 1), "evicted shared undo");
    fs.write(ino, 0, byte_buffer(page, 3));
    check(fs.list_points() == std::vector{last} && fs.stats().history_slots == 4, "prune on eviction");
    fs.sync();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto cold = cut.open(false);
    shora_fs mounted(*cold, vol, mode::check);
    check(
        mounted.list_points() == std::vector{last}
            && mounted.open_point(last.id).read(ino, 0, page) == byte_buffer(page, 2),
        "pruned stale slots resurrected"
    );
}

void full_arena()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 32, 4);
    const auto policy = fs.history_policy();
    check(policy.slots == 192 && policy.period_ns == 3'600'000'000'000, "default history policy");
    for (unsigned i = 0; i < 383; ++i)
    {
        fs.create(std::to_string(i));
    }
    const auto p = fs.sample(1);
    fs.sample(2);
    check(!fs.stats().free_files, "expected full arena");
    fs.create("last");
    rejects([&] { fs.open_point(p.id); });
    check(fs.list_points().empty() && !fs.stats().history_slots, "cache blocked the live allocator");
    rejects([&] { fs.sample(3); });
    check(!fs.sample_if_due(INT64_MAX), "automatic point at full allocation");
    fs.unlink("last");
    const auto next = fs.sample_if_due(INT64_MAX).value();
    fs.sync();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto cold = cut.open(false);
    shora_fs check_fs(*cold, vol, mode::check);
    check(check_fs.open_point(next.id).list().size() == 383, "lost names during slot reuse");
}

void reset()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 384, 4);
    const auto ino = fs.create("lost").ino;
    fs.write(ino, 0, byte_buffer(3 * page, 4));
    fs.write(ino, 4 * page, byte_buffer(19, 0));
    fs.truncate(ino, 5 * page);
    auto p = fs.sample(1);
    auto old = fs.open_point(p.id);
    fs.write(ino, 0, byte_buffer(page, 6));
    fs.write(ino, 2 * page, byte_buffer(3 * page, 7));
    const auto attrs = fs.stat(ino)->attrs;
    check(fs.stats().reclaimable_history == 3 * page && fs.collect(), "best-effort history pinned a zone");
    check(fs.stat(ino)->attrs == attrs && fs.stats().reclaimable_history == 0, "GC changed attributes or charge");
    const std::vector<gap> gaps{
        {0, page, gap::cause::reset},
        {2 * page, 3 * page, gap::cause::reset},
        {4 * page, 4 * page + 19, gap::cause::reset}
    };
    check(old.missing(ino) == gaps, "reset lost wrong bytes");
    const auto failed = fs.keep(p.id, ino);
    check(
        !failed.kept && failed.missing == std::vector<shora_fs::keep_failure>{{ino, "/lost", gaps}}
            && fs.list_keeps().empty(),
        "stale promotion did not report all gaps"
    );
    check(
        old.read(ino, page, page) == byte_buffer(page, 4) && old.read(ino, 3 * page, page) == byte_buffer(page),
        "live fallback or hole"
    );
    check(old.read(ino, 4 * page + 19, page) == byte_buffer(page - 19), "lost clipped suffix");
    rejects([&] { old.read(ino, page - 1, 2); });
    fs.write(ino, 0, byte_buffer(3 * page, 4));
    fs.sync();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto cold = cut.open(false);
    const auto report = shora_fs::fsck(*cold, vol);
    check(report.clean() && report.stale_records == 3, "stale undo vetoed check");
    shora_fs recovered(*cold, vol, mode::check);
    check(recovered.open_point(p.id).missing(ino) == gaps, "recovered missing ranges");
}

void replace_pair(stripe_array& a, const std::shared_ptr<void>& lease, std::uint32_t slot, encoder raw)
{
    raw.bytes.resize(60);
    raw.u32(slot);
    const auto crc = crc32c(raw.bytes);
    raw.bytes.resize(60);
    raw.u32(crc);
    std::array<paged_index::index_change, 2> changes{};
    for (unsigned i = 0; i < 2; ++i)
    {
        paged_index::index_payload value{};
        std::ranges::copy(std::span(raw.bytes).subspan(i * 32ULL, 32), value.begin());
        changes[i] = {2ULL * slot + i, value};
    }
    a.index_apply(vol, index, changes, {}, lease);
}

// Both placements are valid, current and still have the right data
// checksum. Exchanging them must not silently exchange the two pages.
void swapped_placements()
{
    auto rig = fresh();
    auto a = format(rig);
    {
        shora_fs fs(*a, vol, mode::format, 384, 4);
        const auto ino = fs.create("two").ino;
        fs.write(ino, 0, byte_buffer(page, 1));
        fs.write(ino, 2 * page, byte_buffer(page, 2));
        check(fs.keep(0, ino).kept.has_value(), "missing keep for placement test");
        fs.unlink("two");
        fs.sync();
    }
    {
        auto lease = a->acquire_volume(vol);
        std::map<std::uint32_t, encoder> undos;
        const auto count = a->index_stats(index).entries / 2;
        for (std::uint32_t slot = 0; slot < count; ++slot)
        {
            const auto pair = a->index_get_pair(index, 2ULL * slot).value();
            if (pair.front().front() == 9)
            {
                auto& bytes = undos[slot].bytes;
                for (const auto& half : pair)
                {
                    bytes.insert(bytes.end(), half.begin(), half.end());
                }
            }
        }
        check(undos.size() == 2, "expected two displaced owners");
        auto& first = undos.begin()->second.bytes;
        auto& last = undos.rbegin()->second.bytes;
        for (unsigned i = 25; i < 49; ++i)
        {
            std::swap(first[i], last[i]);
        }
        for (auto& [slot, raw] : undos)
        {
            replace_pair(*a, lease, slot, std::move(raw));
        }
        a->flush();
    }
    rejects([&] { shora_fs fs(*a, vol, mode::mount); });
    check(!shora_fs::fsck(*a, vol).complete, "accepted exchanged kept addresses");
}

// Corrupt one field while preserving both the native checksums and
// the position-bound pair checksum. Never patch the reference fixture.
void damage(stripe_array& a, unsigned tag, std::size_t byte, std::uint8_t mask)
{
    auto lease = a.acquire_volume(vol);
    if (!tag)
    {
        auto context = unframe(a.index_context(index));
        context.at(context.size() - byte) ^= mask;
        a.index_apply(vol, index, {}, frame(context), lease);
        return;
    }
    const auto count = a.index_stats(index).entries / 2;
    for (std::uint32_t slot = 0; slot < count; ++slot)
    {
        auto pair = a.index_get_pair(index, 2ULL * slot).value();
        if (pair.front().front() != tag)
        {
            continue;
        }
        encoder raw;
        for (const auto& half : pair)
        {
            raw.bytes.insert(raw.bytes.end(), half.begin(), half.end());
        }
        raw.bytes.at(byte) ^= mask;
        replace_pair(a, lease, slot, std::move(raw));
        return;
    }
    throw std::runtime_error("missing history record");
}

// Each edit below is legal in isolation. The inconsistency appears
// only when merging a before-image with the live namespace at a cut.
void corrupt_names()
{
    auto base = fresh();
    {
        auto a = format(base);
        shora_fs fs(*a, vol, mode::format, 384, 4);
        fs.create("b");
        fs.create("a");
        fs.sample(1);
        check(fs.mkdir("later").ino == 4, "unexpected directory id");
        fs.rename("a", "c");
        fs.sync();
    }
    base.restart();
    const auto refuse = [&](unsigned tag, std::size_t offset, std::uint8_t mask)
    {
        v9_rig rig(base);
        auto a = rig.open();
        damage(*a, tag, offset, mask);
        a->flush();
        rejects([&] { shora_fs fs(*a, vol, mode::mount); });
        rejects([&] { shora_fs fs(*a, vol, mode::check); });
        check(!shora_fs::fsck(*a, vol).complete, "accepted inconsistent historical namespace");
    };
    refuse(11, 46, 'a' ^ 'b'); // Restored name collides with unchanged b.
    refuse(11, 0, 11 ^ 12);    // Restored a is a directory, live c is a file.
    refuse(11, 17, 1 ^ 4);     // Restored a under a directory born after the cut.
    refuse(1, 17, 1 ^ 4);      // Unchanged b under that same directory.
}

void corruptions()
{
    auto base = fresh();
    std::uint64_t id = 0;
    {
        auto a = format(base);
        shora_fs fs(*a, vol, mode::format, 384, 4);
        const auto ino = fs.create(std::string(255, 'a')).ino;
        fs.write(ino, 0, byte_buffer(page, 9));
        fs.truncate(ino, 2 * page);
        fs.truncate(fs.create("untouched").ino, 2 * page);
        id = fs.sample(1).id;
        fs.write(ino, 0, byte_buffer(2 * page, 7));
        fs.sync();
    }
    base.restart();
    if constexpr (!per_request_durability)
    {
        const auto log =
            std::make_shared<memory_device>(std::make_shared<media_image>("test-log", 32_KiB), base.metadata.scheduler);
        rejects(
            [&]
            {
                write_log_fence::bind(
                    {base.metadata.devices, base.devices},
                    vol,
                    {log, {}},
                    write_log_fence::mode::single
                );
            }
        );
    }
    const auto refuse = [&](unsigned tag, std::size_t offset, std::uint8_t mask = 1)
    {
        v9_rig rig(base);
        auto a = rig.open();
        damage(*a, tag, offset, mask);
        a->flush();
        const auto events = rig.metadata.scheduler->events;
        rejects([&] { shora_fs fs(*a, vol, mode::mount); });
        rejects([&] { shora_fs fs(*a, vol, mode::read_only); });
        rejects([&] { shora_fs fs(*a, vol, mode::check); });
        check(
            !shora_fs::fsck(*a, vol).complete && rig.metadata.scheduler->events == events,
            "accepted or repaired unsafe history"
        );
    };
    refuse(0, 8);       // Unexpected keep head.
    refuse(0, 4);       // Unexpected keep count.
    refuse(0, 36);      // History slot count.
    refuse(0, 37);      // Unchanged flag after a named mutation.
    refuse(0, 37, 2);   // Unknown policy flag.
    refuse(8, 25);      // Point backlink.
    refuse(8, 29);      // Point next.
    refuse(8, 17, 8);   // Future inode watermark.
    refuse(8, 59);      // Point padding.
    refuse(9, 0, 6);    // Keep tag in the undo list.
    refuse(9, 1);       // Valid but unchanged inode of the same size.
    refuse(9, 9);       // Unaligned offset.
    refuse(9, 17, 128); // Future death.
    refuse(9, 25);      // Same LBA as live extent.
    refuse(9, 33, 128); // Future generation.
    refuse(9, 42, 128); // Cross WP or EOF.
    refuse(10, 25);     // Hole with an address.
    refuse(10, 10, 16); // Same death and offset as data.
    refuse(11, 17, 3);  // Parent points to regular file.
    refuse(11, 41);     // Bad detail link.
    refuse(13, 1);      // Wrong owner.
    refuse(14, 9);      // Wrong continuation ordinal.
    v9_rig bad(base);
    auto a = bad.open();
    damage(*a, 9, 45, 1); // Stored slice CRC. Keep the marker.
    a->flush();
    const auto report = shora_fs::fsck(*a, vol);
    check(
        report.clean() && report.unreadable_records == 1 && !report.stale_records,
        "cache damage is not a live error"
    );
    rejects([&] { shora_fs::fsck(*a, vol, true); });
    shora_fs fs(*a, vol, mode::mount);
    auto old = fs.open_point(id);
    check(
        old.missing(2) == std::vector<gap>{{0, page, gap::cause::checksum}}
            && old.read(2, page, page) == byte_buffer(page),
        "wrong damaged range"
    );
    rejects([&] { old.read(2, 0, 1); });
    const auto failed = fs.keep(id, 2);
    check(
        !failed.kept && failed.missing.size() == 1 && failed.missing.front().gaps == old.missing(2)
            && fs.list_keeps().empty(),
        "kept a damaged slice"
    );
    check(fs.collect(), "corrupt cache payload pinned GC");
    {
        auto source = base.open();
        shora_fs good(*source, vol, mode::mount);
        good.keep(id, 2).kept.value();
    }
    base.restart();
    refuse(15, 9);
    refuse(15, 17);
    refuse(15, 33);
    refuse(15, 38);
    refuse(15, 42);
    refuse(15, 50);
    refuse(16, 9);
    refuse(16, 25);
    refuse(17, 17);
    refuse(9, 45);
    refuse(0, 73);
}

// Format 3 captures from before the history change. Compare payloads in
// key order, excluding envelope CRCs and masking the host owner and clock.
void ordinary_format(stripe_array& a, unsigned op)
{
    constexpr std::array baseline{0x9a3ec7f8U, 0xaf74d772U, 0x14ead71cU, 0xb0aceec8U};
    auto bytes = unframe(a.index_context(index));
    check(bytes.size() == 88 && a.index_stats(index).entries == 6, "Format 3 context or pair count");
    std::ranges::fill(std::span(bytes).subspan(52, 8), 0);
    std::ranges::fill(std::span(bytes).last(24), 0);
    for (unsigned key = 0; key < 6; key += 2)
    {
        const auto start = bytes.size();
        const auto pair = a.index_get_pair(index, key).value();
        for (const auto& half : pair)
        {
            bytes.insert(bytes.end(), half.begin(), half.end());
        }
        bytes.resize(start + 60);
        if (bytes[start] == 7)
        {
            std::ranges::fill(std::span(bytes).subspan(start + 25, 24), 0);
        }
    }
    check(crc32c(bytes) == baseline.at(op), "changed Format 3 encoding");
}

// A round adds three cuts and 999 first displacements (three slots
// each). Time the first 256 different files, excluding sample and sync.
void scale(unsigned version)
{
    v9_rig rig({raid_layout::mirror, 2}, 12, 128_MiB, {4096, 4096, 4096, 0, 0});
    auto a = format(rig);
    shora_fs fs(
        *a,
        vol,
        mode::format,
        2048,
        version,
        version == 4 ? std::optional(shora_fs::history_options{32000}) : std::nullopt
    );
    const byte_buffer data(page, 5);
    for (unsigned i = 0; i < 1000; ++i)
    {
        fs.write(fs.create(std::to_string(i)).ino, 0, data);
    }
    fs.sync();
    for (unsigned round = 0; round <= 8; ++round)
    {
        const auto slots = fs.stats().history_slots;
        check(slots == 3000ULL * round, "unexpected benchmark charge");
        if (version == 4)
        {
            fs.sample(round);
            fs.sample(round);
            fs.sample(round);
        }
        const auto before = fs.work_counters();
        std::array<std::int64_t, 256> times{};
        for (unsigned i = 0; i < 999; ++i)
        {
            const auto start = std::chrono::steady_clock::now();
            fs.write(i + 2, 0, data);
            if (i < times.size())
            {
                times[i] =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
                        .count();
            }
        }
        const auto work = fs.work_counters();
        if (version == 4)
        {
            check(
                work.history_probes - before.history_probes == 999ULL * 14
                    && work.history_splices - before.history_splices <= 999ULL * 4,
                "history work grew with retention"
            );
        }
        std::ranges::sort(times);
        std::cout << "  format=" << version << " slots=" << slots << " median_ns=" << times[times.size() / 2] << '\n';
        if (version == 3)
        {
            return;
        }
    }
}

void rollback()
{
    auto rig = fresh();
    bool fail = false;
    array_options options;
    options.test_hook = [&](std::string_view site, std::uint64_t)
    {
        require(!fail || site != "history.before", errc::io, "injected publish failure");
        return false;
    };
    auto array = rig.create(8, 16_KiB, options);
    array->create_volume(vol, 8);
    shora_fs fs(*array, vol, mode::format, 384, 4, shora_fs::history_options{133});
    const auto ino = fs.create("hot").ino;
    const byte_buffer old(page, 1);
    const byte_buffer next(page, 2);
    for (unsigned i = 0; i < 130; ++i)
    {
        fs.write(ino, i * 2ULL * page, old);
    }
    const auto p = fs.sample(0);
    fs.truncate_zero(ino);
    const auto view = fs.open_point(p.id);
    const auto bill = fs.stats();
    fail = true;
    rejects([&] { fs.sample(1); });
    rejects([&] { fs.write(ino, 0, next); });
    rejects([&] { fs.keep(p.id, ino); });
    fail = false;
    check(
        fs.list_keeps().empty() && !fs.stats().kept_history && fs.list_points() == std::vector{p}
            && view.read(ino, 0, page) == old && fs.stat(ino)->size == 0
            && fs.stats().history_slots == bill.history_slots
            && fs.stats().reclaimable_history == bill.reclaimable_history,
        "aborted eviction or promotion changed catalogue"
    );
    const auto saved = fs.keep(p.id, ino).kept.value();
    const auto acquired = fs.open_keep(saved.id);
    fail = true;
    rejects([&] { fs.release(saved.id); });
    fail = false;
    check(
        fs.list_keeps() == std::vector{saved} && fs.stats().kept_history == bill.reclaimable_history
            && !fs.stats().reclaimable_history && acquired.read(ino, 0, page) == old,
        "aborted release changed selection or charge"
    );
    fs.release(saved.id);
    const auto before = fs.work_counters();
    const auto cut = fs.sample(2);
    check(fs.work_counters().history_pruned - before.history_pruned == 32, "unbounded point pruning");
    rejects([&] { view.stat(ino); });
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto a = copy.open();
    shora_fs cold(*a, vol, mode::mount);
    for (unsigned i = 0; i < 5; ++i)
    {
        cold.write(ino, 0, next);
    }
    check(
        cold.stats().history_slots == 3 && cold.open_point(cut.id).read(ino, 0, page).empty(),
        "pruning failed to resume after restart"
    );
}

void keeps()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 384, 4, shora_fs::history_options{8});
    const auto dir = fs.mkdir("tree").ino;
    const auto sub = fs.mkdir("sub", dir).ino;
    const auto ino = fs.create("file", sub).ino;
    const auto other = fs.create("other", dir).ino;
    fs.create("outside");
    const byte_buffer data(3 * page, 8);
    fs.write(ino, 0, data);
    fs.truncate(other, 9 * page);
    const auto point = fs.sample(10);
    rejects([&] { fs.keep(point.id, 1); });
    const auto file = fs.keep(0, ino).kept.value();
    const auto before = fs.open_keep(file.id);
    check(
        !before.stat(other) && !before.lookup("/outside") && before.list(dir).size() == 1
            && before.lookup("/tree/sub/file")->ino == ino && !fs.stats().kept_history,
        "wrong file keep membership or double charge"
    );
    fs.write(ino, 0, byte_buffer(page, 5));
    const auto tree = fs.keep(point.id, dir).kept.value();
    const auto old = fs.open_keep(tree.id);
    check(fs.stats().kept_history == page && fs.stats().used == 4 * page, "duplicated keep payload");
    fs.write(other, page, byte_buffer(15, 1));
    fs.rename("sub", "moved", dir, 1);
    fs.unlink("file", sub, true);
    fs.truncate(ino, page + 5);
    fs.reclaim(ino);
    fs.create("late", dir);
    for (unsigned i = 0; i < 10; ++i)
    {
        fs.sample(i);
    }
    rejects([&] { fs.open_point(point.id); });
    check(
        old.read(ino, 0, SIZE_MAX) == data && old.read(other, 0, SIZE_MAX) == byte_buffer(9 * page)
            && old.list(dir).size() == 2 && !old.lookup("/tree/late"),
        "mutated keep"
    );
    check(fs.stats().kept_history == data.size(), "kept orphan charge");
    fs.release(file.id);
    fs.release(file.id);
    rejects([&] { before.stat(ino); });
    check(fs.stats().kept_history == data.size(), "released shared bytes");
    fs.sync();
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open();
    const auto report = shora_fs::fsck(*b, vol);
    check(report.clean() && report.keeps == 1 && report.kept_history == data.size(), "wrong keep fsck");
    shora_fs cold(*b, vol, mode::mount);
    check(
        cold.list_keeps() == std::vector{tree} && cold.open_keep(tree.id).read(ino, 0, SIZE_MAX) == data,
        "cold directory keep"
    );
    cold.release(tree.id);
    check(!cold.stats().kept_history && cold.stats().reclaimable_history == data.size(), "release bill");
}

void large_keep()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 384, 4);
    auto dir = fs.mkdir("d").ino;
    for (unsigned i = 0; i < 130; ++i)
    {
        auto ino = fs.create(std::to_string(i), dir).ino;
        fs.write(ino, 0, byte_buffer(page, i));
    }
    const auto id = fs.keep(0, dir).kept->id;
    for (unsigned i = 0; i < 130; ++i)
    {
        fs.unlink(std::to_string(i), dir);
    }
    fs.sync();
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open();
    shora_fs cold(*b, vol, mode::mount);
    check(cold.open_keep(id).list(dir).size() == 130 && cold.stats().kept_history == 130 * page, "large manifest");
    cold.release(id);
    cold.sample(5);
    auto reset = copy.fork(power_cut_policy::drop_all);
    auto c = reset.open();
    shora_fs resumed(*c, vol, mode::mount);
    check(resumed.list_keeps().empty() && !resumed.stats().kept_history, "interrupted release");
    for (unsigned n = 0; n < 4; ++n)
    {
        resumed.sample(n);
    }
    check(resumed.stats().history_slots == 5 && resumed.collect(), "reclamation after interrupted release");
}

void unavailable_keep()
{
    auto rig = fresh();
    array_options options;
    options.stripe_cache_bytes = 0;
    auto a = rig.create(8, 16_KiB, options);
    a->create_volume(vol, 8);
    shora_fs fs(*a, vol, mode::format, 384, 4);
    const auto dir = fs.mkdir("dir").ino;
    const auto left = fs.create("a", dir).ino;
    const auto right = fs.create("b", dir).ino;
    fs.write(left, 0, byte_buffer(16_KiB, 2));
    fs.write(right, page, byte_buffer(16_KiB, 3));
    const auto cut = fs.sample(2);
    const auto slots = fs.stats().history_slots;
    for (const auto& media : rig.media)
    {
        for (const auto& [at, bytes] : media->pages)
        {
            if (bytes->front() == 2 || bytes->front() == 3)
            {
                media->corrupt(at * page);
            }
        }
    }
    const auto result = fs.keep(cut.id, dir);
    const std::vector<shora_fs::keep_failure> missing{
        {left, "/dir/a", {{0, 4 * page, gap::cause::unreadable}}},
        {right, "/dir/b", {{page, 5 * page, gap::cause::unreadable}}}
    };
    check(
        !result.kept && result.missing == missing && fs.list_keeps().empty() && fs.stats().history_slots == slots,
        "incomplete live verification or partial directory promotion"
    );
}

// Mounts check the placement of kept data before serving reads.
// The checker and every read of the keep still find a damaged copy.
void unread_keep()
{
    auto rig = fresh();
    constexpr std::size_t size = 8_MiB;
    std::uint64_t ino = 0;
    std::uint64_t id = 0;
    {
        auto a = format(rig);
        shora_fs fs(*a, vol, mode::format, 384, 4, shora_fs::history_options{1024, 100});
        ino = fs.create("old").ino;
        for (std::size_t at = 0; at < size; at += 1_MiB)
        {
            fs.write(ino, at, byte_buffer(1_MiB, 33));
        }
        id = fs.keep(0, ino).kept->id;
        for (std::size_t at = 0; at < size / 2; at += 1_MiB)
        {
            fs.write(ino, at, byte_buffer(1_MiB, 34));
        }
        fs.sync();
        check(fs.stats().kept_history == size / 2, "wrong kept bytes");
    }
    auto bytes = [](const v9_rig& r)
    {
        std::uint64_t n = 0;
        for (const auto& d : r.simulated)
        {
            n += d->data.read_bytes;
        }
        return n;
    };
    for (auto access : {mode::mount, mode::read_only, mode::check})
    {
        auto cold = rig.fork(power_cut_policy::drop_all);
        auto a = cold.open(access == mode::mount);
        const auto before = bytes(cold);
        shora_fs fs(*a, vol, access);
        if (access == mode::check)
        {
            check(fs.tree_stats().payload_read == size + size / 2 && bytes(cold) > before, "short history check");
        }
        else
        {
            check(!fs.tree_stats().payload_read && bytes(cold) == before, "mount read live or kept data");
        }
        check(fs.open_keep(id).read(ino, 0, 1) == byte_buffer(1, 33), "lost kept data");
    }
    // The first appended run is kept now. Damage it on both members.
    auto bad = rig.fork(power_cut_policy::drop_all);
    for (const auto& media : bad.media)
    {
        media->corrupt(media->pages.begin()->first * page);
    }
    for (auto access : {mode::read_only, mode::mount})
    {
        bad.restart();
        auto a = bad.open(access == mode::mount);
        shora_fs fs(*a, vol, access);
        check(fs.read(ino, 0, 1) == byte_buffer(1, 34), "damaged keep blocked the live file");
        const auto view = fs.open_keep(id);
        check(!view.missing(ino).empty(), "damaged keep reported as complete");
        rejects([&] { view.read(ino, 0, page); });
    }
    bad.restart();
    auto a = bad.open(false);
    rejects([&] { shora_fs fs(*a, vol, mode::check); });
    check(!shora_fs::fsck(*a, vol).clean(), "checker missed damaged kept data");
}

// A member stores a relocated keep wrongly while reporting success.
// The old placement stays in charge, so nothing kept is lost.
void damaged_relocation()
{
    auto rig = fresh();
    auto a = format(rig);
    std::uint64_t id = 0;
    std::uint64_t ino = 0;
    const byte_buffer data(4 * page, 21);
    {
        shora_fs fs(*a, vol, mode::format, 384, 4);
        ino = fs.create("moved").ino;
        fs.write(ino, 0, data);
        id = fs.keep(0, ino).kept->id;
        fs.write(ino, 0, byte_buffer(4 * page, 22));
        fs.write(fs.create("dead").ino, 0, byte_buffer(64 * page, 1));
        fs.unlink("dead");
        fs.sync();
    }
    a.reset();
    std::array<std::size_t, 2> sites{};
    {
        auto control = rig.fork(power_cut_policy::drop_all);
        auto array = control.open();
        shora_fs fs(*array, vol, mode::mount);
        const auto& trace = control.metadata.scheduler->trace;
        const auto first = trace.size();
        check(fs.collect() && fs.stats().relocated >= 4 * page, "no relocation");
        // Kept runs follow the live ones, so damage the last payload.
        for (auto at = first; at < trace.size(); ++at)
        {
            for (unsigned i = 0; i < 2; ++i)
            {
                if (trace[at] == "disk-" + std::to_string(i) + ":advance-wp")
                {
                    sites.at(i) = at + 1;
                }
            }
        }
        check(sites[0] && sites[1], "missing member writes");
    }
    auto bad = rig.fork(power_cut_policy::drop_all);
    {
        auto array = bad.open();
        shora_fs fs(*array, vol, mode::mount);
        for (unsigned i = 0; i < 2; ++i)
        {
            bad.simulated[i]->data.silent = v9_device::damage{sites.at(i), 100};
        }
        rejects([&] { fs.collect(); });
    }
    auto cut = bad.fork(power_cut_policy::persist_all);
    auto array = cut.open(false);
    const shora_fs cold(*array, vol, mode::check);
    check(cold.open_keep(id).read(ino, 0, SIZE_MAX) == data, "lost a keep to a bad relocation");
}

// A version that ends exactly where a write starts does not cover it.
void touching_eof()
{
    auto spent = [](std::uint64_t middle)
    {
        auto rig = fresh();
        auto a = format(rig);
        shora_fs fs(*a, vol, mode::format, 384, 4);
        const auto ino = fs.create("file").ino;
        fs.write(ino, 0, byte_buffer(8 * page, 1));
        fs.sample(1);
        fs.truncate(ino, middle * page);
        fs.sample(2);
        fs.truncate(ino, 2 * page);
        fs.sample(3);
        fs.truncate(ino, page);
        fs.sample(4);
        const auto before = fs.stats().history_slots;
        fs.write(ino, 4 * page, byte_buffer(page, 2));
        return fs.stats().history_slots - before;
    };
    check(spent(4) == spent(3), "recorded a page no version can read");
}

void full_release()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 32, 4);
    const auto ino = fs.create("hot").ino;
    fs.write(ino, 0, byte_buffer(page, 8));
    const auto id = fs.keep(0, ino).kept.value().id;
    fs.write(ino, 0, byte_buffer(page, 9));
    fs.create(std::string(23, 'a'));
    for (unsigned i = 0; i < 378; ++i)
    {
        fs.create(std::to_string(i));
    }
    rejects([&] { fs.sample(1); });
    rejects([&] { fs.keep(0, ino); });
    check(fs.open_keep(id).read(ino, 0, page) == byte_buffer(page, 8), "full arena lost keep");
    fs.release(id);
    check(
        fs.list_keeps().empty() && !fs.stats().kept_history && fs.stats().free_files >= 2,
        "release required free slots"
    );
    fs.create("reused");
    fs.sync();
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open(false);
    shora_fs cold(*b, vol, mode::check);
    check(
        cold.list_keeps().empty() && cold.lookup("reused") && !cold.stats().history_slots,
        "descriptor resurrected after reuse"
    );
}

// Spread a small tree across more radix pages than can be replaced
// together in a dense arena. Truncation alone changes only the inode.
void scattered()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 32, 4);
    const auto ino = fs.create("scattered").ino;
    for (unsigned i = 0; i < 12; ++i)
    {
        for (unsigned j = 0; j < 15; ++j)
        {
            fs.create(std::to_string(15 * i + j));
        }
        fs.write(ino, 2ULL * i * page, byte_buffer(page, 42));
    }
    for (unsigned i = 0; i < 185; ++i)
    {
        fs.create("pad" + std::to_string(i));
    }
    fs.sample(1);
    fs.truncate_zero(ino);
    fs.sync();
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open(false);
    shora_fs cold(*b, vol, mode::check);
    check(
        cold.list_points().empty() && !cold.stat(ino)->size && !cold.stats().history_slots,
        "disposable undo blocked a live edit"
    );
}

// A shadow batch of 128 reused slots can touch more leaves than
// a dense 32-page arena has left for copy-on-write.
void scattered_shadow()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 32, 4, shora_fs::history_options{320});
    const auto ino = fs.create("sparse").ino;
    for (unsigned i = 0; i < 257; ++i)
    {
        fs.write(ino, 2ULL * i * page, byte_buffer(page, i));
    }
    for (unsigned i = 0; i < 246; ++i)
    {
        fs.create(std::to_string(i));
    }
    for (unsigned i = 0; i < 246; i += 2)
    {
        fs.unlink(std::to_string(i));
    }
    const auto p = fs.sample(1);
    fs.truncate_zero(ino);
    fs.sync();
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open(false);
    shora_fs cold(*b, vol, mode::check);
    check(
        !cold.stat(ino)->size && cold.open_point(p.id).read(ino, 2 * page, page) == byte_buffer(page, 1),
        "scattered shadow lost a displacement"
    );
}

void release_over_budget()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 32, 4, shora_fs::history_options{3});
    const auto ino = fs.create("one").ino;
    fs.write(ino, 0, byte_buffer(page, 7));
    const auto p = fs.sample(1);
    const auto saved = fs.keep(p.id, ino).kept.value();
    fs.write(ino, 0, byte_buffer(page, 8));
    check(fs.list_points() == std::vector{p} && fs.stats().kept_history == page, "wrong cache charge");
    fs.release(saved.id);
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open();
    shora_fs cold(*b, vol, mode::mount);
    check(
        cold.list_points().empty() && cold.list_keeps().empty() && !cold.stats().kept_history
            && cold.stats().reclaimable_history == page,
        "release left an over-budget cache"
    );
    cold.sample(3);
    check(cold.stats().history_slots == 1 && !cold.stats().reclaimable_history, "unselected history survived pruning");
}

void pressure()
{
    v9_rig rig({raid_layout::mirror, 2}, 8, 32_MiB, {4096, 16, 16, 0, 0});
    auto a = rig.create(4, 16_KiB);
    a->create_volume(vol, 4);
    shora_fs fs(*a, vol, mode::format, 32, 4);
    const auto ino = fs.create("file").ino;
    const byte_buffer data(16 * page, 5);
    fs.write(ino, 0, data);
    const auto id = fs.keep(0, ino).kept->id;
    fs.write(ino, 0, byte_buffer(32 * page, 7));
    check(fs.stats().used == 48 * page && fs.stats().kept_history == data.size(), "missing kept charge");
    rejects([&] { fs.write(ino, 0, byte_buffer(page, 9)); });
    check(fs.open_keep(id).read(ino, 0, SIZE_MAX) == data, "space pressure destroyed a keep");
    fs.release(id);
    fs.write(ino, 0, byte_buffer(page, 9));
    check(fs.collections() && !fs.stats().kept_history, "release did not restore append space");
}

// Fill every pair while the disposable cache competes for the same
// arena. A first mapping must be able to reuse the last cached pair.
void competing_allocations()
{
    auto rig = fresh();
    auto a = format(rig);
    shora_fs fs(*a, vol, mode::format, 32, 4);
    const auto ino = fs.create("first").ino;
    for (unsigned i = 1; i < 383; ++i)
    {
        if (i % 7 == 0)
        {
            fs.sample(i);
        }
        fs.create(std::to_string(i));
    }
    fs.write(ino, 0, byte_buffer(page, 4));
    fs.write(ino, 2 * page, byte_buffer(page, 5));
    check(fs.list_points().empty() && !fs.stats().history_slots, "cache displaced live metadata");
    rejects([&] { fs.create("overflow"); });
    fs.unlink("1");
    fs.create("again");
    fs.unlink("2");
    fs.sample(100);
    fs.unlink("3");
    const auto hour = fs.history_policy().period_ns;
    check(!fs.sample_if_due(-1, hour - 1), "early sample during a clock rollback");
    check(fs.sample_if_due(-1, hour)->time_ns == -1, "clock rollback stopped sampling");
    check(!fs.sample_if_due(INT64_MAX, 2 * hour), "suspend manufactured unchanged samples");
    fs.sync();
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto b = copy.open(false);
    shora_fs cold(*b, vol, mode::check);
    check(cold.read(ino, 2 * page, page) == byte_buffer(page, 5) && cold.lookup("again"), "full arena recovery");
}

// Median service time for the first edit per file, excluding the
// sample and final sync. Each operation starts with a fresh mirror.
void operation_costs(unsigned variant)
{
    for (const auto* op : {"create", "overwrite", "append", "unlink"})
    {
        auto rig = fresh();
        auto a = format(rig);
        shora_fs fs(*a, vol, mode::format, 384, variant ? 4 : 3);
        const byte_buffer data(page, 9);
        std::array<std::int64_t, 256> times{};
        const std::string_view name(op);
        if (name != "create")
        {
            for (unsigned i = 0; i < times.size(); ++i)
            {
                fs.write(fs.create(std::to_string(i)).ino, 0, data);
            }
        }
        fs.sync();
        if (variant == 2)
        {
            fs.sample(42);
        }
        for (unsigned i = 0; i < times.size(); ++i)
        {
            const auto path = std::to_string(i);
            const auto start = std::chrono::steady_clock::now();
            if (name == "create")
            {
                fs.create(path);
            }
            else if (name == "unlink")
            {
                fs.unlink(path);
            }
            else
            {
                fs.write(i + 2, name == "append" ? page : 0, data);
            }
            times[i] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
        }
        fs.sync();
        std::ranges::sort(times);
        std::cout << "  operation=" << name << " variant=" << variant << " median_ns=" << times[times.size() / 2]
                  << " history_slots=" << fs.stats().history_slots << '\n';
    }
}

void costs()
{
    for (unsigned op = 0; op < 4; ++op)
    {
        for (unsigned variant = 0; variant < 3; ++variant)
        {
            auto rig = fresh();
            auto model = std::make_shared<timing_model>(2);
            for (unsigned i = 0; i < 2; ++i)
            {
                auto disk = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
                rig.metadata.devices[i] = disk.metadata;
                rig.devices[i] = disk.data;
            }
            auto array = format(rig);
            shora_fs fs(*array, vol, mode::format, 384, variant ? 4 : 3);
            auto ino = fs.create("old").ino;
            fs.write(ino, 0, byte_buffer(page, 1));
            fs.sync();
            if (variant == 2)
            {
                fs.sample(42);
            }
            const auto before = fs.stats().history_slots;
            const auto base = model->totals();
            if (op < 2)
            {
                fs.write(ino, op * page, byte_buffer(page, 2));
            }
            else if (op == 2)
            {
                fs.rename("old", "new");
            }
            else
            {
                fs.unlink("old");
            }
            fs.sync();
            const auto count = (model->totals() - base).commands;
            if (!variant)
            {
                ordinary_format(*array, op);
            }
            const auto delta = fs.stats().history_slots - before;
            constexpr std::array expected{3U, 2U, 4U, 5U};
            check(delta == (variant == 2 ? expected[op] : 0), "history pair cost");
            check(per_request_durability || count == 2, "unexpected mirror command count");
            std::cout << "  op=" << op << " variant=" << variant << " slots=" << delta << " commands=" << count << '\n';
        }
    }
}
} // namespace

void shorafs_history_tests()
{
    competing_allocations();
    for (unsigned i = 0; i < 3; ++i)
    {
        operation_costs(i);
    }
    scale(3);
    scale(4);
    rollback();
    keeps();
    large_keep();
    full_release();
    release_over_budget();
    scattered();
    scattered_shadow();
    unavailable_keep();
    unread_keep();
    damaged_relocation();
    touching_eof();
    pressure();
    costs();
    namespace_edits();
    sparse();
    eviction();
    full_arena();
    reset();
    corrupt_names();
    corruptions();
    swapped_placements();
}
} // namespace tau::shora::test
