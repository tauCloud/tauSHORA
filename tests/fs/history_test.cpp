#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/fs/write_log_fence.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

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
        raw.bytes.resize(60);
        raw.u32(slot);
        const auto crc = crc32c(raw.bytes);
        raw.bytes.resize(60);
        raw.u32(crc);
        std::array<paged_index::index_change, 2> changes{};
        for (unsigned i = 0; i < 2; ++i)
        {
            std::ranges::copy(std::span(raw.bytes).subspan(i * 32ULL, 32), pair[i].begin());
            changes[i] = {2ULL * slot + i, pair[i]};
        }
        a.index_apply(vol, index, changes, {}, lease);
        return;
    }
    throw std::runtime_error("missing history record");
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
        rejects([&] { shora_fs fs(*a, vol, mode::check); });
        check(
            !shora_fs::fsck(*a, vol).complete && rig.metadata.scheduler->events == events,
            "accepted or repaired unsafe history"
        );
    };
    refuse(0, 8);       // Reserved keep head.
    refuse(0, 4);       // Reserved keep count.
    refuse(0, 36);      // History slot count.
    refuse(0, 37);      // Unchanged flag after a named mutation.
    refuse(0, 37, 2);   // Unknown policy flag.
    refuse(8, 25);      // Point backlink.
    refuse(8, 29);      // Point next.
    refuse(8, 17, 8);   // Future inode watermark.
    refuse(8, 59);      // Point padding.
    refuse(9, 0, 6);    // Reserved keep tag.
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
    check(fs.collect(), "corrupt cache payload pinned GC");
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
    costs();
    namespace_edits();
    sparse();
    eviction();
    full_arena();
    reset();
    corruptions();
}
} // namespace tau::shora::test
