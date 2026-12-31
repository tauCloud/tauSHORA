#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fs_namespace.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;

// The directory index borrows each inode's file object. Exercise both
// inline names and heap strings across storage changes and node reuse.
void namespace_keys(unsigned version)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    auto array = rig.create(8);
    array->create_volume("keys", 8);
    shora_fs fs(*array, "keys", mode::format, 384, version);
    const auto left = fs.mkdir("left").ino;
    const auto right = fs.mkdir("right").ino;
    const std::string prefix(254, 'x');
    const std::string large = prefix + "b";
    auto input = large;
    const auto ino = fs.create(input, left).ino;
    input.assign(255, 'z');
    const auto victim = fs.create("z", right).ino;
    const auto retained = fs.create(large, right).ino;
    fs.create(prefix + "a", left);
    fs.create(prefix + "c", left);
    const byte_buffer data(4096, 0x52);
    fs.write(ino, 0, data);
    fs.sync();
    const auto snapshot = fs.list(left);
    check(snapshot.size() == 3 && snapshot[1].ino == ino, "namespace order and caller name lifetime");

    const auto verify = [&](const shora_fs& mounted, bool renamed)
    {
        const auto a = mounted.list(left);
        const auto b = mounted.list(right);
        const auto owner = renamed ? right : left;
        const auto active = renamed ? "z" : large;
        check(a.size() == (renamed ? 2U : 3U) && b.size() == 2, "namespace size after replacement");
        check(a.front().name == prefix + "a" && a.back().name == prefix + "c", "adjacent long names");
        check(b.front().ino == retained && b.back().ino == (renamed ? ino : victim), "destination order");
        check(
            mounted.lookup(large, left).has_value() != renamed && mounted.stat(victim).has_value() != renamed,
            "victim identity"
        );
        const auto f = mounted.lookup(active, owner);
        check(f && f->parent == owner && f->ino == ino && f->size == data.size(), "moved file key");
        check(mounted.read(ino, 0, data.size()) == data, "moved file data");
    };

    rejects([&] { fs.rename(large, "right", left, shora_fs::root); });
    verify(fs, false);
    const auto move = [&](bool forward)
    {
        std::string dest = forward ? "z" : large;
        fs.rename(forward ? large : "z", dest, forward ? left : right, forward ? right : left);
        dest.assign(255, 'y');
    };
    move(true);
    verify(fs, true);
    // A power cut may see either complete namespace before sync. Once
    // synced, only the replacement and its original data may remain.
    for (const bool barrier : {false, true})
    {
        if (barrier)
        {
            fs.sync();
        }
        auto cut = rig.fork(power_cut_policy::drop_all);
        auto opened = cut.open(false);
        shora_fs cold(*opened, "keys", mode::check);
        verify(cold, barrier || !cold.lookup(large, left));
    }
    for (unsigned i = 0; i < 16; ++i)
    {
        move(false);
        fs.write(ino, 4096, data);
        const auto longer = fs.lookup(large, left);
        check(longer && longer->size == 8192 && !fs.lookup("z", right), "cross-directory name after write");
        fs.truncate(ino, 4096);
        const auto shorter = fs.lookup(large, left);
        check(shorter && shorter->size == 4096, "long name after truncate");
        move(true);
        fs.create(large, left);
        fs.unlink(large, left);
        verify(fs, true);
    }
    check(snapshot[1].name == large && snapshot[1].parent == left, "earlier listing owns its names");
    fs.unlink("z", right);
    fs.unlink(large, right);
    fs.rmdir("right");
    const auto again = fs.mkdir("right").ino;
    check(again != right && fs.list(again).empty(), "recreated directory has no stale entries");
}

void deep_parent_walk()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    constexpr auto depth = 2048U;
    {
        auto array = rig.create(8);
        array->create_volume("ns", 8);
        shora_fs fs(*array, "ns", mode::format, 384, 3);
        fs.create("leaf");
        fs.create("sibling");
        auto dest = shora_fs::root;
        for (unsigned i = 0; i < depth; ++i)
        {
            dest = fs.mkdir("d", dest).ino;
        }
        fs.rename("leaf", "leaf", shora_fs::root, dest);
        fs.rename("sibling", "sibling", shora_fs::root, dest);
        fs.sync();
        array->checkpoint();
    }
    {
        auto cut = rig.fork(power_cut_policy::drop_all);
        auto array = cut.open(false);
        shora_fs::bounded_reader reader(*array, "ns");
        const auto leaf = reader.stat(2).value();
        check(
            leaf.parent == depth + 3 && reader.lookup("leaf", leaf.parent)->ino == leaf.ino,
            "bounded reader walks the full deep path"
        );
    }
    for (const bool writable : {false, true})
    {
        auto cut = rig.fork(power_cut_policy::drop_all);
        auto array = cut.open(writable);
        shora_fs fs(*array, "ns", writable ? mode::mount : mode::check);
        auto parent = shora_fs::root;
        for (unsigned i = 0; i < depth; ++i)
        {
            const auto child = fs.lookup("d", parent);
            check(child && child->directory, "every directory in a deep chain survives");
            parent = child->ino;
        }
        const auto first = fs.lookup("leaf", parent);
        const auto second = fs.lookup("sibling", parent);
        check(
            first && second && first->ino == 2 && second->ino == 3,
            "early inodes traverse a shared chain of newer parents"
        );
    }
}

void namespace_recovery()
{
    using shape = namespace_image::shape;
    for (const auto kind : {shape::empty, shape::long_names, shape::nested})
    {
        v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
        const auto image = [&]
        {
            auto array = rig.create(8);
            array->create_volume("ns", 8);
            shora_fs fs(*array, "ns", mode::format, 384, 3);
            // More slots than the local record cache. The 255-byte names
            // share several full continuations before diverging.
            namespace_image result(fs, kind, 321);
            array->checkpoint();
            return result;
        }();
        {
            auto cut = rig.fork(power_cut_policy::drop_all);
            auto array = cut.open(false);
            shora_fs::bounded_reader reader(*array, "ns");
            image.verify(reader);
            check(!reader.lookup("absent"), "reader negative lookup");
        }
        for (const bool writable : {false, true})
        {
            auto cut = rig.fork(power_cut_policy::drop_all);
            auto array = cut.open(writable);
            shora_fs fs(*array, "ns", writable ? mode::mount : mode::check);
            check(fs.writable() == writable, "namespace access mode");
            image.verify(fs);
            if (writable)
            {
                fs.create("after");
                fs.sync();
                auto again = cut.fork(power_cut_policy::drop_all);
                auto reopened = again.open(false);
                shora_fs check_fs(*reopened, "ns", mode::check);
                check(
                    check_fs.lookup("after").has_value() && check_fs.entry_count() == image.records.size() + 1,
                    "post-recovery namespace publication"
                );
            }
            else
            {
                rejects([&] { fs.create("after"); });
            }
        }
    }
}

// Walk twice the size of the verified-slot cache. Exercise clean paths,
// active overlays, physical metadata failures and slot reuse.
void walk_reuse()
{
    v9_rig rig({raid_layout::mirror, 2}, 10, 1_GiB, physical_geometry{4096, 512, 512, 0, 0});
    constexpr auto id = "fs/vol";
    constexpr unsigned count = 1024;
    constexpr auto stride = 8_KiB;
    {
        std::function<void(std::uint64_t)> probe;
        array_options options;
        options.test_hook = [&](const char* point, std::uint64_t key)
        {
            if (std::string_view(point) == "index.scan_pair" && probe)
            {
                probe(key);
            }
            return false;
        };
        auto array = rig.create(8, 64_KiB, options);
        array->create_volume("vol", 8);
        shora_fs fs(*array, "vol", mode::format, 512, 3);
        array->set_index_cache_pages(id, 256);
        auto ino = fs.create("sparse").ino;
        for (unsigned i = 0; i < count; ++i)
        {
            fs.write(ino, i * stride, byte_buffer(4_KiB, 7));
        }
        // Retire an active leaf between two nearby probes after
        // warmup. Evict the new clean page as well. The second probe
        // must refetch it through the authenticated root.
        unsigned probes = 0;
        std::uint64_t previous = UINT64_MAX;
        std::optional<std::uint64_t> reads;
        bool retired = false;
        probe = [&](std::uint64_t first)
        {
            if (retired)
            {
                return;
            }
            if (reads)
            {
                check(array->index_stats(id).reads > *reads, "stale overlay shortcut survived checkpoint");
                retired = true;
                return;
            }
            if (++probes > 256 && first / 64 == previous / 64 && first >= 64)
            {
                const auto before = array->index_stats(id);
                check(array->index_get_pair(id, first).has_value(), "missing scan pair");
                const auto now = array->index_stats(id);
                if (before.hits == now.hits && before.reads == now.reads)
                {
                    array->checkpoint();
                    array->set_index_cache_pages(id, 1);
                    check(array->index_get(id, 0).has_value(), "evict retired overlay");
                    array->set_index_cache_pages(id, 256);
                    reads = array->index_stats(id).reads;
                }
            }
            previous = first;
        };
        check(fs.extent_count(ino) == count && retired, "missed an overlay during the scan");
        probe = {};
        check(fs.extent_count(ino) == count, "rewarm all leaves after mid-walk eviction");
        fs.write(fs.create("dead").ino, 0, byte_buffer(2_MiB, 5));
        fs.unlink("dead");
        fs.sync();
        array->checkpoint();
        const auto old = fs.tree_stats();
        const auto before = array->index_stats(id);
        check(fs.extent_count(ino) == count, "walk fragmented tree");
        const auto after = array->index_stats(id);
        const auto warm = fs.tree_stats();
        check(
            warm.nodes_read - old.nodes_read == count && warm.slot_loads - old.slot_loads >= count / 2
                && after.reads == before.reads
                && after.hits - before.hits < (warm.slot_loads - old.slot_loads) * (before.height + 1),
            "warm full walk verifies all extents with fewer radix lookups"
        );

        // Locate an extent leaf in the second half of the walk, well
        // past the first few paths. Evict before each media fault.
        const auto part = array->index_get(id, (2 + 7 * count / 8) * 2ULL).value();
        auto damage = [&](std::size_t member)
        {
            auto& disk = *rig.metadata.media[member];
            bool found = false;
            for (auto& [key, page] : disk.pages)
            {
                if (!std::ranges::search(*page, std::string_view("tauSHORA-index-page")).empty()
                    && !std::ranges::search(*page, part).empty())
                {
                    disk.corrupt((key + 1) * v9_media::page_size - 1);
                    found = true;
                }
            }
            check(found, "failed to find simulated extent leaf");
            array->set_index_cache_pages(id, 1);
            check(array->index_get(id, 0).has_value(), "evict the damaged page");
            array->set_index_cache_pages(id, 256);
        };
        const auto bounded = [&]
        {
            auto cut = rig.fork(power_cut_policy::drop_all);
            auto reopened = cut.open(false);
            shora_fs::bounded_reader reader(*reopened, "vol");
            check(reader.stat(ino)->allocated == count * 4_KiB, "cold sparse file allocation");
        };
        damage(0);
        bounded();
        check(fs.extent_count(ino) == count, "single damaged leaf copy has a healthy peer");
        damage(1);
        rejects(bounded);
        const auto resets = fs.work_counters().resets;
        const auto start = fs.tree_stats().nodes_read;
        rejects([&] { fs.collect(); });
        check(
            fs.tree_stats().nodes_read > start + count / 2 && fs.work_counters().resets == resets,
            "a failed independent audit must block even a dead source reset"
        );
        damage(1);
        damage(0);
        check(fs.collect() && fs.work_counters().resets == resets + 1, "retry from a fresh root after read failure");
        array->set_index_cache_pages(id, 1);
        const auto cold = array->index_stats(id);
        check(
            fs.extent_count(ino) == count && array->index_stats(id).reads - cold.reads >= count / 2,
            "a tiny radix cache falls back to regular reads"
        );
        array->set_index_cache_pages(id, 256);
        fs.truncate(ino, count / 2 * stride);
        const auto other = fs.create("reuse").ino;
        for (unsigned i = 0; i < count / 2; ++i)
        {
            fs.write(other, i * stride, byte_buffer(4_KiB, 9));
        }
        check(
            fs.extent_count(ino) == count / 2 && fs.extent_count(other) == count / 2,
            "overlay and reused slots belong to current roots only"
        );
        fs.sync();
    }
    rig.restart({0});
    auto array = rig.open(false);
    shora_fs fs(*array, "vol", mode::check);
    const auto sparse = fs.lookup("sparse").value();
    const auto other = fs.lookup("reuse").value();
    check(
        fs.extent_count(sparse.ino) == count / 2 && fs.extent_count(other.ino) == count / 2
            && fs.read(sparse.ino, (count / 2 - 1) * stride, 4_KiB) == byte_buffer(4_KiB, 7)
            && fs.read(other.ino, (count / 2 - 1) * stride, 4_KiB) == byte_buffer(4_KiB, 9),
        "cacheless degraded restart after slot reuse"
    );
}

void resize_zones(native_rig& rig, std::uint32_t blocks)
{
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, blocks, blocks, 0, 0}, 7);
    }
    rig.restart();
}

void four_members()
{
    for (auto raid : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        native_rig rig({raid, 4}, 512, 7);
        for (auto& disk : rig.media)
        {
            disk = std::make_shared<zoned_media_image>(disk->data->identity, physical_geometry{512, 256, 256, 0, 0}, 7);
        }
        rig.restart();
        byte_buffer expected(600_KiB + 17, 41);
        constexpr auto far = static_cast<std::uint64_t>(INT64_MAX) - 1;
        {
            stripe_array array(rig.metadata.create(), rig.devices, 5, 16_KiB);
            array.create_volume("vol", 5);
            shora_fs fs(array, "vol", mode::format, 0, 3);
            auto ino = fs.create("file").ino;
            fs.write(ino, 0, expected);
            check(fs.extent_count(ino) > 1, "extent ends at a volume zone boundary");
            fs.write(ino, 251_KiB + 9, byte_buffer(64_KiB, 67));
            std::fill_n(expected.begin() + 251_KiB + 9, 64_KiB, 67);
            fs.truncate(ino, 397_KiB + 37);
            expected.resize(397_KiB + 37);
            fs.write(ino, far, byte_buffer{89});
            rejects([&] { fs.write(ino, far, byte_buffer{1, 2}); });
            fs.sync();
            array.checkpoint();
        }
        if (raid == raid_layout::stripe)
        {
            rig.restart();
        }
        else
        {
            rig.restart({1});
        }
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
        shora_fs fs(array, "vol", mode::check);
        check(
            fs.read(2, 0, expected.size()) == expected && fs.read(2, expected.size(), 4_KiB) == byte_buffer(4_KiB),
            "512-byte member split and sparse extension across layouts"
        );
        check(
            fs.stat(2)->size == INT64_MAX && fs.read(2, far - 1, 3) == byte_buffer({0, 89}),
            "last signed file offset with 4 KiB rounding"
        );
    }
}

void large_extent(bool cache)
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 2048);
    byte_buffer expected(8_MiB);
    std::mt19937 rng(97431); // NOLINT(bugprone-random-generator-seed) Reproducible oracle.
    for (auto& b : expected)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 0, 3);
        const auto ino = fs.create("long").ino;
        // Exercise a non-aligned checkpoint when appending to an existing extent.
        fs.write(ino, 0, std::span(expected).first(68_KiB));
        fs.write(ino, 68_KiB, std::span(expected).subspan(68_KiB, 1_MiB - 68_KiB));
        fs.write(ino, 1_MiB, std::span(expected).subspan(1_MiB));
        check(fs.extent_count(ino) == 1 && fs.stats().live == expected.size(), "8 MiB sequential extent");
        fs.sync();
        array.checkpoint();
    }
    rig.restart();
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", mode::mount);
        const auto ino = fs.lookup("long")->ino;
        if (cache)
        {
            fs.configure_split_cache(128_KiB);
        }
        const auto mounted = fs.tree_stats();
        check(mounted.payload_read == 0 && mounted.proofs_read == 11, "metadata-only mount and bounded proof chain");
        check(
            fs.read(ino, 7_MiB + 83, 1) == byte_buffer{expected[7_MiB + 83]} && fs.tree_stats().payload_read == 64_KiB,
            "verify only the requested region of a large extent"
        );
        const auto before = fs.tree_stats().payload_read;
        const auto batch = fs.read(ino, 3_MiB, 1_MiB);
        check(
            std::ranges::equal(batch, std::span(expected).subspan(3_MiB, 1_MiB))
                && fs.tree_stats().payload_read - before == 1_MiB,
            "exact verified interval of a larger extent reads once"
        );
        fs.write(ino, 4_MiB, byte_buffer(4_MiB, 17));
        std::fill(expected.begin() + 4_MiB, expected.end(), 17);
        check(
            fs.collect() && fs.stats().relocated == 4_MiB && fs.stats().live == expected.size(),
            "GC publishes a large extent across device requests"
        );
        if (cache)
        {
            const auto start = fs.tree_stats();
            fs.write(ino, 140_KiB, byte_buffer(4_KiB, 0x63));
            std::fill_n(expected.begin() + 140_KiB, 4_KiB, 0x63);
            check(
                fs.tree_stats().split_cache_hits == start.split_cache_hits + 1
                    && fs.tree_stats().payload_read == start.payload_read,
                "verified GC copy did not warm destination split hints"
            );
        }
        check(fs.read(ino, 0, expected.size()) == expected, "preserve checksums through GC");
        for (unsigned i = 0; i < 96; ++i)
        {
            const auto offset = rng() % (expected.size() - 16_KiB);
            byte_buffer patch(1 + rng() % 16_KiB, static_cast<std::uint8_t>(rng()));
            fs.write(ino, offset, patch);
            std::ranges::copy(patch, std::span(expected).subspan(offset).begin());
            if (i % 24 == 23)
            {
                check(fs.read(ino, 0, expected.size()) == expected, "random splits preserve partial checksums");
            }
        }
        fs.truncate(ino, 1337_KiB + 13);
        expected.resize(1337_KiB + 13);
        fs.truncate(ino, 2_MiB);
        expected.resize(2_MiB);
        fs.sync();
        array.checkpoint();
    }
    rig.restart({0});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(
        fs.tree_stats().payload_read >= fs.stats().live && fs.read(2, 0, expected.size()) == expected,
        "check reads all data and a sparse extension never exposes clipped bytes"
    );
}

// Cutting one page at each possible position in a 64 KiB checksum
// interval exercises every suffix shift, including a full interval.
void split_steps()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 512);
    byte_buffer expected(2_MiB);
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = static_cast<std::uint8_t>((i % 4096 + i / 4096 * 31) % 251);
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 0, 3);
        const auto ino = fs.create("split").ino;
        fs.write(ino, 0, expected);
        const auto before = fs.tree_stats().payload_read;
        for (unsigned i = 0; i < 16; ++i)
        {
            const auto offset = i * (128_KiB + 4_KiB);
            byte_buffer patch(4_KiB, static_cast<std::uint8_t>(i + 1));
            fs.write(ino, offset, patch);
            std::ranges::copy(patch, std::span(expected).subspan(offset).begin());
        }
        fs.sync();
        check(fs.tree_stats().payload_read == before, "aligned overwrite read old data");
        check(fs.stats().live == expected.size() && fs.collect(), "mixed slice victim not eligible");
        check(fs.stats().relocated == expected.size() - 16 * 4_KiB, "GC copied superseded pages");
        fs.sync();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(fs.tree_stats().payload_read == expected.size(), "relocated extents retained old proof margins");
    check(fs.read(2, 0, expected.size()) == expected, "rebased suffix proofs after all page-aligned splits");
}

void sparse_tree()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 256);
    constexpr std::uint64_t stride = std::uint64_t{1} << 40;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 0, 3);
        auto ino = fs.create("sparse").ino;
        for (unsigned i = 0; i < 255; ++i)
        {
            // Alternate shortest and longest remaining offset to trigger both double rotations.
            const auto key = i % 2 ? 254 - i / 2 : i / 2;
            fs.write(ino, key * stride, byte_buffer{static_cast<std::uint8_t>(key + 1)});
        }
        check(
            fs.extent_count(ino) == 255 && fs.stats().live == 255 * 4_KiB,
            "sparse writes only allocate touched pages"
        );
        fs.sync();
        array.checkpoint();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    {
        shora_fs fs(array, "vol", mode::mount);
        const auto info = fs.lookup("sparse").value();
        const auto before = fs.tree_stats();
        check(
            before.nodes_read == 255 && before.max_height <= 11 && !before.payload_read
                && before.overlap_bitmap_bytes <= 8_MiB,
            "balanced tree with bounded physical validation"
        );
        check(
            fs.read(info.ino, 243 * stride, 1) == byte_buffer{244}
                && fs.tree_stats().nodes_read - before.nodes_read <= before.max_height,
            "point read follows one search path"
        );
        const auto read = fs.tree_stats().payload_read;
        check(
            fs.read(info.ino, 243 * stride + 4096, 4096) == byte_buffer(4096) && fs.tree_stats().payload_read == read,
            "holes do not issue data I/O"
        );
        fs.truncate(info.ino, 128 * stride);
        check(fs.extent_count(info.ino) == 128 && fs.stats().live == 128 * 4_KiB, "large range deletion");
        const auto victim = fs.create("victim").ino;
        fs.write(victim, 0, byte_buffer(128_KiB, 9));
        fs.rename("sparse", "victim");
        check(
            fs.stats().live == 128 * 4_KiB && fs.read(info.ino, 127 * stride, 1) == byte_buffer{128},
            "replacement can reuse victim slots without losing live accounting"
        );
        fs.sync();
    }
    {
        shora_fs fs(array, "vol", mode::mount);
        auto ino = fs.lookup("victim")->ino;
        check(fs.extent_count(ino) == 128, "rebalanced deletion survives remount");
        fs.truncate_zero(ino);
        fs.write(ino, 17, byte_buffer{1});
        fs.unlink("victim");
        check(!fs.stats().live && !fs.entry_count(), "truncate, slot reuse and unlink retire all extents");
        fs.sync();
    }
    shora_fs check_empty(array, "vol", mode::check);
    check(!check_empty.entry_count(), "no leaked tree slots");
}

void exhausted_split(bool cache)
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 64);
    stripe_array array(rig.metadata.create(), rig.devices, 5, 4096);
    array.create_volume("vol", 5);
    byte_buffer expected(128_KiB, 31);
    {
        // 32 pages provide 768 slots. The source inode, attributes, extent
        // and proof occupy four, then 382 empty files consume the rest.
        shora_fs fs(array, "vol", mode::format, 32, 3);
        if (cache)
        {
            fs.configure_split_cache(4_KiB);
        }
        auto ino = fs.create("file").ino;
        fs.write(ino, 0, expected);
        for (unsigned i = 0; i < 382; ++i)
        {
            fs.create("empty-" + std::to_string(i));
        }
        const auto written = fs.stats().written;
        rejects([&] { fs.write(ino, 64_KiB, byte_buffer(4_KiB, 59)); });
        check(
            fs.stats().written == written && fs.stats().live == expected.size() && fs.extent_count(ino) == 1
                && fs.read(ino, 0, expected.size()) == expected,
            "failed split leaves old data and allocation untouched"
        );
        fs.unlink("empty-0");
        fs.write(ino, 64_KiB, byte_buffer(4_KiB, 59));
        std::fill_n(expected.begin() + 64_KiB, 4_KiB, 59);
        fs.sync();
    }
    shora_fs fs(array, "vol", mode::check);
    check(
        fs.extent_count(2) == 3 && fs.read(2, 0, expected.size()) == expected,
        "retry reuses retired slots after ENOSPC"
    );
}

void writeback_capacity()
{
    // Four usable 256 KiB zones and an evacuation target. Nominal zone
    // length is twice its capacity, so the address stride cannot fund data.
    native_rig rig({raid_layout::mirror, 2}, 4096);
    for (auto& disk : rig.media)
    {
        disk = std::make_shared<zoned_media_image>(disk->data->identity, physical_geometry{4096, 128, 64, 0, 0}, 7);
    }
    rig.restart();
    const auto full = [](auto operation)
    {
        try
        {
            operation();
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "append capacity must report ENOSPC");
            return;
        }
        check(false, "deferred write exceeded append capacity");
    };
    const byte_buffer original(1_MiB - 4_KiB, 0x41);
    const byte_buffer append(128_KiB, 0x53);
    {
        native_rig tiny({raid_layout::mirror, 2}, 4096);
        resize_zones(tiny, 64);
        stripe_array array(tiny.metadata.create(), tiny.devices, 5, 4096);
        array.create_volume("single", 1);
        shora_fs fs(array, "single", mode::format, 64, 3);
        const auto ino = fs.create("file").ino;
        fs.write(ino, 0, append);
        fs.write(ino, 0, append);
        fs.sync();
        auto media = std::make_shared<media_image>("scratch", 1_MiB);
        fs.enable_staging(std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()));
        full([&] { fs.write(ino, 0, byte_buffer{7}); });
        fs.sync();
        check(fs.read(ino, 0, append.size()) == append, "dead bytes cannot fund a single-zone overwrite");
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 64, 3);
        const auto file = fs.create("data").ino;
        const auto hole = fs.create("sparse").ino;
        fs.write(file, 0, original);
        fs.truncate(hole, 4_KiB);
        fs.sync();
        fs.enable_append_batching(true);
        auto media = std::make_shared<media_image>("scratch", 1_MiB);
        fs.enable_staging(std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()));
        full([&] { fs.write(file, 4095, byte_buffer{2, 3}); });
        // One staged byte in an existing hole consumes the final page.
        // An immediate bypass on another inode must honour that promise.
        fs.write(hole, 2, byte_buffer{7});
        check(fs.staging_stats().dirty == 4_KiB, "last usable page stages");
        full([&] { fs.write(file, original.size(), byte_buffer{3}); });
        check(!fs.staging_stats().dirty && fs.stats().live == 1_MiB, "direct append displaced a dirty page");
        full([&] { fs.write(file, 0, byte_buffer(4_KiB, 6)); });
        full([&] { fs.write(file, original.size(), append); });
        fs.sync();
        fs.sync();
        check(fs.read(file, 0, 1_MiB) == original && fs.read(hole, 2, 1) == byte_buffer{7}, "failed writes leaked");

        fs.grow(6, 0);
        fs.write(file, original.size(), append);
        check(fs.work_counters().append_calls == 1, "growth failed to restore the append window");
        fs.sync();
        array.close();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(fs.read(2, original.size(), append.size()) == append && fs.read(3, 2, 1) == byte_buffer{7}, "lost retry");
}

void writeback_reservations()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 256);
    byte_buffer expected(128_KiB, 31);
    const byte_buffer patch(4_KiB, 59);
    const byte_buffer tail(128_KiB, 99);
    const auto full = [](auto operation)
    {
        try
        {
            operation();
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "metadata exhaustion must report ENOSPC");
            return;
        }
        check(false, "unexpectedly consumed reserved metadata");
    };
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 96, 3);
        const auto ino = fs.create("file").ino;
        fs.write(ino, 0, expected);
        for (unsigned i = 0; i < 1150; ++i)
        {
            fs.create("empty-" + std::to_string(i));
        }
        fs.sync();
        auto media = std::make_shared<media_image>("scratch", 1_MiB);
        fs.enable_staging(std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()));
        fs.enable_append_batching(true);
        const auto other = fs.lookup("empty-0")->ino;
        full([&] { fs.write(ino, 64_KiB, patch); });
        full([&] { fs.write(other, 0, tail); });
        check(
            !fs.staging_stats().dirty && !fs.stat(other)->size && fs.read(ino, 0, expected.size()) == expected,
            "full arena rejected updates before either window acknowledged them"
        );
        fs.sync();

        // Free exactly one worst-case staged page. The slot bitmap, the
        // unallocated suffix, and edits recycling old slots share a budget.
        for (unsigned i = 1; i <= 4; ++i)
        {
            fs.unlink("empty-" + std::to_string(i));
        }
        fs.write(ino, 64_KiB, patch);
        check(fs.staging_stats().dirty == patch.size(), "staged page holds its reservation");
        full([&] { fs.create("intruder"); });
        full([&] { fs.rename("file", std::string(255, 'r')); });
        full([&] { fs.write(other, 0, byte_buffer(96_KiB, 1)); });
        fs.rename("file", "moved");
        media->online = false;
        rejects([&] { fs.sync(); });
        full([&] { fs.create("failed-drain"); });
        media->online = true;
        fs.sync();
        std::ranges::copy(patch, expected.begin() + 64_KiB);
        check(!fs.staging_stats().dirty && fs.read(ino, 0, expected.size()) == expected, "retry published old credit");

        // With one pending overwrite and one append on different inodes,
        // the namespace may use only space beyond both obligations.
        for (unsigned i = 5; i <= 28; ++i)
        {
            fs.unlink("empty-" + std::to_string(i));
        }
        fs.write(ino, 4_KiB, patch);
        fs.write(other, 0, tail);
        check(fs.staging_stats().dirty && fs.stat(other)->size == tail.size(), "both volatile windows active");
        full(
            [&]
            {
                for (unsigned i = 0; i < 10; ++i)
                {
                    fs.create("new-" + std::to_string(i));
                }
            }
        );
        fs.grow_metadata(128);
        std::ranges::copy(patch, expected.begin() + 4_KiB);
        check(!fs.staging_stats().dirty && fs.read(other, 0, tail.size()) == tail, "growth drained both windows");

        // Renaming onto a staged victim drops only the victim's credit.
        fs.write(ino, 12_KiB, patch);
        fs.write(other, 8_KiB, patch);
        fs.rename("moved", "empty-0");
        check(fs.staging_stats().dirty == patch.size() && !fs.stat(other), "replace discarded one pending page");
        std::ranges::copy(patch, expected.begin() + 12_KiB);
        fs.sync();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(
        fs.read(fs.lookup("empty-0")->ino, 0, expected.size()) == expected,
        "cacheless degraded recovery after ENOSPC"
    );
}

// Refresh the slot CRC after tampering. Structural validation and data
// verification must still reject a self-consistent outer envelope.
void corruption()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 64);
    stripe_array array(rig.metadata.create(), rig.devices, 5, 4096);
    array.create_volume("vol", 5);
    {
        shora_fs fs(array, "vol", mode::format, 0, 3);
        fs.write(fs.create("a").ino, 0, byte_buffer(128_KiB, 1));
        fs.write(fs.create("b").ino, 0, byte_buffer(4096, 1));
        const auto dir = fs.mkdir("dir").ino;
        auto child = fs.mkdir("child", dir).ino;
        for (unsigned i = 0; i < 120; ++i)
        {
            child = fs.mkdir("next", child).ino;
        }
        fs.sync();
    }
    // Keep the entry count unchanged so the read itself must catch a
    // missing half. Also alter each half without refreshing the slot CRC.
    for (std::uint64_t key : {4, 5})
    {
        const auto half = array.index_get("fs/vol", key).value();
        const auto spare = array.index_limit("fs/vol") - 1;
        check(!array.index_get("fs/vol", spare), "test requires a spare slot");
        auto modify = [&](std::optional<paged_index::index_payload> value, bool displace)
        {
            const std::array<paged_index::index_change, 2> changes{
                {{key, value}, {spare, displace ? std::optional{half} : std::nullopt}}
            };
            array.index_apply("vol", "fs/vol", changes, {}, array.acquire_volume("vol"));
        };
        modify({}, true);
        rejects([&] { shora_fs fs(array, "vol", mode::mount); });
        rejects([&] { shora_fs::bounded_reader reader(array, "vol"); });
        auto bad = half;
        bad.front() ^= 1;
        modify(bad, false);
        rejects([&] { shora_fs fs(array, "vol", mode::mount); });
        rejects([&] { shora_fs::bounded_reader reader(array, "vol"); });
        modify(half, false);
    }
    auto corrupt = [&](std::uint32_t slot, std::size_t offset, std::uint8_t delta, std::uint64_t bad_crc_ino = 0)
    {
        std::array<paged_index::index_change, 2> original{};
        byte_buffer raw;
        for (unsigned i = 0; i < 2; ++i)
        {
            const auto key = slot * 2ULL + i;
            auto half = array.index_get("fs/vol", key).value();
            original[i] = {key, half};
            raw.insert(raw.end(), half.begin(), half.end());
        }
        raw.at(offset) ^= delta;
        for (unsigned i = 0; i < 4; ++i)
        {
            raw[60 + i] = static_cast<std::uint8_t>(slot >> (8 * i));
        }
        const auto crc = crc32c(raw);
        for (unsigned i = 0; i < 4; ++i)
        {
            raw[60 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
        }
        auto damaged = original;
        for (unsigned i = 0; i < 2; ++i)
        {
            std::ranges::copy(std::span(raw).subspan(i * 32ULL, 32), damaged[i].value->begin());
        }
        auto lease = array.acquire_volume("vol");
        array.index_apply("vol", "fs/vol", damaged, {}, lease);
        lease.reset();
        for (auto access : {mode::mount, mode::read_only, mode::bounded_read_only})
        {
            if (bad_crc_ino)
            {
                shora_fs fs(array, "vol", access);
                try
                {
                    fs.read(bad_crc_ino, 23, 1);
                    check(false, "served a byte with a bad extent CRC");
                }
                catch (const error& e)
                {
                    check(e.code == errc::corrupt, "wrong error for a bad extent CRC");
                }
            }
            else
            {
                rejects([&] { shora_fs fs(array, "vol", access); });
            }
        }
        rejects([&] { shora_fs fs(array, "vol", mode::check); });
        rejects([&] { shora_fs::bounded_reader reader(array, "vol"); });
        lease = array.acquire_volume("vol");
        array.index_apply("vol", "fs/vol", original, {}, lease);
    };
    corrupt(4, 1, 3);        // duplicate inode number
    corrupt(4, 25, 4);       // inode chain points back to slot 4
    corrupt(4, 29, 4);       // extent slot 6 -> 2
    corrupt(4, 33, 4);       // attribute slot 5 -> 1
    corrupt(4, 17, 3);       // parent becomes earlier regular inode 2
    corrupt(4, 38, 3);       // duplicate sibling name "b" -> "a"
    corrupt(7, 17, 4);       // parent becomes child inode 5, forming a cycle
    corrupt(7, 17, 1 ^ 125); // parent becomes the last descendant
    corrupt(7, 17, 1 ^ 254); // parent does not exist
    corrupt(7, 37, 252);     // length 3 -> 255 without continuation slots
    corrupt(2, 1, 1);        // owner
    corrupt(2, 21, 1);       // proof before file start
    corrupt(2, 22, 16);      // unmapped whole interval
    corrupt(6, 22, 1);       // proof beyond write pointer
    corrupt(2, 53, 3);       // wrong height
    corrupt(2, 54, 1);       // proof now points to the owning node
    corrupt(2, 58, 16);      // invalid checksum shift
    corrupt(3, 1, 1);        // wrong proof owner
    corrupt(3, 9, 1);        // invalid checkpoint count
    corrupt(3, 10, 1, 2);    // invalid partial checksum with intact payload and full CRC
    corrupt(6, 41, 1, 3);    // invalid whole-run CRC with intact native shards
    corrupt(6, 25, 32);      // physical alias with identical content across inodes
    shora_fs restored(array, "vol", mode::check);
    check(restored.stats().live == 132_KiB, "restore tree after fault injection");
}

// The opt-in append window may be smaller than the independent
// in-place overwrite window. Neither may retain an older EOF.
void append_windows()
{
    const auto refuses = [](errc reason, auto operation)
    {
        try
        {
            operation();
        }
        catch (const error& e)
        {
            check(e.code == reason, "unexpected append window error");
            return;
        }
        check(false, "accepted invalid append window");
    };
    v9_rig media({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 2048, 2048, 0, 0});
    byte_buffer expected(8_MiB, 3);
    const auto chunk = [&](unsigned index) { return std::span(expected).subspan(index * 1_MiB, 1_MiB); };
    {
        auto a = media.create(8);
        a->create_volume("vol", 8);
        shora_fs fs(*a, "vol", mode::format, 8192, 3);
        if (per_request_durability)
        {
            refuses(errc::unsupported, [&] { fs.enable_append_batching(true, 2_MiB); });
            return;
        }
        refuses(errc::invalid, [&] { fs.enable_append_batching(false, 2_MiB); });
        refuses(errc::invalid, [&] { fs.enable_append_batching(true, 0, true, true); });
        for (const auto bytes : {1_MiB, 2_MiB + 4096, 9_MiB})
        {
            refuses(errc::invalid, [&] { fs.enable_append_batching(true, bytes); });
        }
        fs.enable_append_batching(true, 2_MiB);
        auto stage = std::make_shared<media_image>("stage", 1_MiB);
        fs.enable_staging(std::make_shared<memory_device>(stage, std::make_shared<simulation_scheduler>()));
        const auto ino = fs.create("group").ino;
        for (unsigned i = 0; i < 4; ++i)
        {
            chunk(i).front() = static_cast<std::uint8_t>(i);
            fs.write(ino, i * 1_MiB, chunk(i));
            check(fs.stats().written == ((i + 1) / 2) * 2_MiB, "unexpected publication boundary");
            check(
                fs.stat(ino)->size == (i + 1) * 1_MiB && fs.read(ino, i * 1_MiB, 1) == byte_buffer{chunk(i).front()},
                "pending group visibility"
            );
        }
        std::fill_n(expected.begin() + 1_MiB, 3_MiB, 0x5a);
        fs.write(ino, 1_MiB, std::span(expected).subspan(1_MiB, 3_MiB));
        check(fs.work_counters().overwrite_batches == 0, "append limit changed overwrite budget");
        fs.write(ino, 4_MiB, chunk(4));
        refuses(errc::resource, [&] { fs.enable_append_batching(true, 3_MiB); });
        check(
            fs.work_counters().overwrite_bytes == 3_MiB && fs.work_counters().append_bytes == 4_MiB,
            "drain overwrite before append"
        );
        fs.rename("group", "new");
        check(fs.work_counters().append_bytes == 5_MiB, "rename orders the pending append");
        fs.write(ino, 5_MiB, std::span(expected).subspan(5_MiB, 2_MiB));
        check(
            fs.work_counters().append_bytes == 5_MiB && fs.stat(ino)->size == 7_MiB,
            "full window request uses direct path"
        );
        fs.write(ino, 7_MiB, chunk(7));
        fs.sync();
        check(
            fs.work_counters().append_bytes == 6_MiB && fs.work_counters().append_batches == 4
                && fs.staging_stats().staged == 0 && fs.staging_stats().bypass == 11_MiB,
            "window sync and T1 bypass"
        );
        fs.enable_append_batching(true);
    }
    auto cold = media.fork(power_cut_policy::drop_all);
    cold.restart({0});
    auto a = cold.open(false);
    shora_fs fs(*a, "vol", mode::check);
    check(
        !fs.lookup("group") && fs.lookup("new") && fs.read(2, 0, expected.size()) == expected,
        "cacheless grouped append after member loss"
    );
}

// A 12 MiB logical zone takes an 8 MiB window and a 4 MiB tail.
// Failure on the shorter drain rolls back exactly the unacknowledged call.
void aligned_append_failure()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 2048, 1536, 0, 0});
    auto counts = std::make_shared<native_io_counts>();
    rig.devices[3] = std::make_shared<counted_zoned_device>(rig.devices[3], counts);
    auto a = rig.create(8);
    a->create_volume("v", 8);
    shora_fs fs(*a, "v", mode::format, 8192, 3);
    fs.enable_append_batching(true, 8_MiB, true, true);
    const auto ino = fs.create("aligned").ino;
    const byte_buffer data(1_MiB, 0x5a);
    for (unsigned i = 0; i < 8; ++i)
    {
        fs.write(ino, i * 1_MiB, data);
    }
    fs.sync();
    for (unsigned i = 8; i < 11; ++i)
    {
        fs.write(ino, i * 1_MiB, data);
    }
    check(fs.stats().written == 8_MiB && fs.stat(ino)->size == 11_MiB, "unexpected short window");
    counts->before_write = [] { throw error(errc::io, "failed last member at boundary"); };
    rejects([&] { fs.write(ino, 11_MiB, data); });
    check(a->poisoned() && fs.stat(ino)->size == 11_MiB, "failed short publication kept wrong suffix");
    rejects([&] { fs.sync(); });
    auto cut = rig.fork(power_cut_policy::persist_all);
    auto reader = cut.open(false);
    shora_fs cold(*reader, "v", mode::check);
    check(
        cold.stat(ino)->size == 8_MiB && cold.read(ino, 0, 8_MiB) == byte_buffer(8_MiB, 0x5a),
        "failed short publication changed durable prefix"
    );
}

void append_window_cuts(unsigned mib, bool align = false)
{
    // An acknowledged prefix, followed by one atomic extension.
    // Neither the buffered prefix of that extension nor mixed contents
    // may reappear independently after a cut.
    const bool large = mib == 8;
    const bool partial = align && mib == 4;
    const auto blocks = large || partial ? 2048U : align ? 512U : 1024U;
    const auto layout = partial ? raid_layout::raid5 : raid_layout::raid10;
    v9_rig rig({layout, 4}, 12, 128_MiB, {4096, blocks, blocks, 0, 0});
    const auto window = mib * 1_MiB;
    byte_buffer expected(window + 1_MiB, 0x56);
    for (unsigned i = 0; i <= mib; ++i)
    {
        expected[i * 1_MiB] = static_cast<std::uint8_t>(1 + i);
    }
    {
        auto a = rig.create(8);
        a->create_volume("vol", 8);
        shora_fs fs(*a, "vol", mode::format, 4096, 3);
        fs.write(fs.create("group").ino, 0, std::span(expected).first(1_MiB));
        fs.sync();
    }
    const auto stable = rig.fork(power_cut_policy::drop_all);
    bool synced = false;
    const auto exercise = [&](v9_rig& image, std::optional<fault_plan> fail)
    {
        synced = false;
        if (large)
        {
            for (auto& member : image.devices)
            {
                auto counts = std::make_shared<native_io_counts>();
                counts->queued_write_bytes = 4_MiB;
                member = std::make_shared<counted_zoned_device>(member, counts);
            }
        }
        auto a = image.open();
        shora_fs fs(*a, "vol", mode::mount);
        if (align)
        {
            // Seed the cold stream to 2 MiB without changing the target
            // file prefix. RAID10 has 2 MiB of space left. RAID5 has
            // 22 MiB left and realigns the 6 MiB window in 4 MiB.
            fs.write(fs.create("seed").ino, 0, std::span(expected).first(1_MiB));
            fs.sync();
        }
        fs.enable_append_batching(true, partial ? 6_MiB : align ? 8_MiB : window, large || align, align);
        auto& scheduler = *image.metadata.scheduler;
        for (unsigned i = 1; i < mib; ++i)
        {
            fs.write(2, i * 1_MiB, std::span(expected).subspan(i * 1_MiB, 1_MiB));
        }
        check(!fs.work_counters().append_batches && fs.stat(2)->size == window, "unexpected early append publication");
        const auto start = scheduler.events;
        if (fail)
        {
            fail->event += start;
            scheduler.plan = fail;
        }
        const auto before = a->concurrency_stats().journal_transactions;
        fs.write(2, window, std::span(expected).last(1_MiB));
        check(
            fs.work_counters().append_batches == 1 && a->concurrency_stats().journal_transactions == before,
            "window needs one publication without a foreground barrier"
        );
        fs.sync();
        synced = true;
        check(fs.work_counters().append_batches == 1, "one complete append group");
        a->checkpoint();
        return scheduler.events - start;
    };
    const auto verify = [&](const v9_rig& image, power_cut_policy policy, std::size_t seed)
    {
        auto cut = image.fork(policy, seed);
        auto a = cut.open(false);
        shora_fs fs(*a, "vol", mode::check);
        const auto size = require_value(fs.stat(2), errc::corrupt, "lost prefix").size;
        check(size == expected.size() || (!synced && size == 1_MiB), "partially published append group");
        check(
            std::ranges::equal(fs.read(2, 0, expected.size()), std::span(expected).first(size)),
            "append group contents after interruption"
        );
    };
    v9_rig control(stable);
    const auto events = exercise(control, {});
    check(events > 2 && synced, "missing append fault sites");
    verify(control, power_cut_policy::drop_all, 8601);
    unsigned checks = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t site = 0; site < events; ++site)
        {
            v9_rig live(stable);
            bool fired = false;
            try
            {
                exercise(live, fault_plan{site, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "append fault missed");
            for (auto policy :
                 {power_cut_policy::drop_all, power_cut_policy::persist_all, power_cut_policy::random_subset})
            {
                verify(live, policy, 8601 + site);
                ++checks;
            }
        }
    }
    std::cout << "  append group " << mib << " MiB recovery checks=" << checks << " sites=" << events << '\n';
}

void direct_after_tier_loss()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 1024);
    byte_buffer expected(128_KiB + 1_MiB, 7);
    std::fill_n(expected.begin(), 128_KiB, 3);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 0, 3);
        fs.enable_append_batching(true);
        auto media = std::make_shared<media_image>("tier", 1_MiB);
        fs.enable_staging(std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()));
        const auto ino = fs.create("file").ino;
        fs.write(ino, 0, std::span(expected).first(128_KiB));
        check(!fs.stats().written, "small prefix stays buffered");
        fs.write(ino, 128_KiB, std::span(expected).subspan(128_KiB));
        check(
            fs.stats().written == expected.size() && fs.extent_count(ino) == 1,
            "direct append drains prefix before extending the extent"
        );
        fs.sync();
        fs.write(ino, 4_KiB, byte_buffer(4_KiB, 11));
        check(fs.staging_stats().dirty == 4_KiB, "dirty overwrite before tier loss");
        media->online = false;
        rejects([&] { fs.write(ino, expected.size(), byte_buffer(1_MiB, 9)); });
        rejects([&] { fs.sync(); });
        check(
            fs.stat(ino)->size == expected.size() && fs.stats().written == expected.size(),
            "failed staged drain cannot expose the following direct append"
        );
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(fs.read(2, 0, 3_MiB) == expected, "cacheless recovery keeps the acknowledged prefix and append");
}

void cow_budget(bool tiny, bool cache_edits = false)
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 512);
    const unsigned pages = tiny ? 32 : 96;
    const unsigned count = tiny ? 14 : 50;
    byte_buffer expected(count * 8_KiB, 11);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, pages, 3);
        const auto ino = fs.create("file").ino;
        const auto aux = fs.create("aux").ino;
        // Place consecutive extent records on distinct radix leaves.
        // The directory still has logical slots, but one COW batch
        // changing every leaf would need more free pages than exist.
        for (unsigned i = 0; i < count; ++i)
        {
            fs.write(ino, i * 8_KiB, byte_buffer(8_KiB, 11));
            fs.write(aux, i * 4_KiB, byte_buffer(4_KiB, 33));
            for (unsigned j = 0; j < 15; ++j)
            {
                fs.create("empty-" + std::to_string(i * 15 + j));
            }
        }
        for (unsigned i = 0; i < 90; ++i)
        {
            fs.create("pad-" + std::to_string(i));
        }
        fs.sync();
        array.checkpoint();
        const auto stats = array.index_stats("fs/vol");
        check(stats.used_pages + count > pages, "fragmented arena did not force a COW boundary");
        fs.enable_append_batching(true);
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("scratch", 1_MiB),
                std::make_shared<simulation_scheduler>()
            ),
            cache_edits
        );
        unsigned completed = 0;
        for (; completed < count; ++completed)
        {
            try
            {
                fs.write(ino, completed * 8_KiB, byte_buffer(4_KiB, 27));
            }
            catch (const error& e)
            {
                check(tiny && e.code == errc::no_space, "unexpected refusal under COW pressure");
                break;
            }
            std::fill_n(expected.begin() + completed * 8_KiB, 4_KiB, 27);
        }
        check(fs.staging_stats().dirty == (tiny ? 0 : count * 4_KiB), "unexpected direct or staged admission");
        fs.sync();
        check(
            (tiny || fs.staging_stats().packed_runs > 1) && !fs.staging_stats().dirty && !array.poisoned()
                && fs.read(ino, 0, expected.size()) == expected,
            "fragmented updates drained without poisoning the native queue"
        );
        if (completed < count)
        {
            // The preview already accounted for a possible checkpoint.
            // Retrying after a real one still must not submit any data.
            array.checkpoint();
            const auto written = fs.stats().written;
            rejects([&] { fs.write(ino, completed * 8_KiB, byte_buffer(4_KiB, 27)); });
            check(!array.poisoned() && fs.stats().written == written, "oversized single page submitted data");
        }
        // Use every remaining slot. COW pressure must not truncate the
        // namespace or prevent slot reuse, growth or subsequent writes.
        const auto space = pages * 24 - (4 + 32 * count + completed + 180);
        for (unsigned i = 0; i < space / 2; ++i)
        {
            fs.create("more-" + std::to_string(i));
        }
        rejects([&] { fs.create("over"); });
        fs.unlink("more-0");
        fs.create("reuse");
        fs.grow_metadata(2 * pages);
        for (; completed < count; ++completed)
        {
            fs.write(ino, completed * 8_KiB, byte_buffer(4_KiB, 27));
            std::fill_n(expected.begin() + completed * 8_KiB, 4_KiB, 27);
        }
        fs.write(ino, 0, byte_buffer(4_KiB, 97));
        std::fill_n(expected.begin(), 4_KiB, 97);
        fs.sync();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(fs.read(2, 0, expected.size()) == expected && fs.lookup("reuse"), "recovery after COW pressure");
}

void packed_splice(bool cache_edits = false)
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    resize_zones(rig, 2048);
    byte_buffer expected(8_MiB);
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = static_cast<std::uint8_t>(i / 4096 % 251);
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 5, 64_KiB);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 0, 3);
        const auto ino = fs.create("file").ino;
        fs.enable_append_batching(true);
        fs.write(ino, 0, expected);
        fs.sync();
        auto media = std::make_shared<media_image>("scratch", 16_MiB);
        fs.enable_staging(
            std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()),
            cache_edits
        );
        auto update = [&](std::size_t offset, std::size_t length, std::uint8_t value)
        {
            fs.write(ino, offset, byte_buffer(length, value));
            std::fill_n(expected.begin() + offset, length, value);
        };
        auto payload = fs.tree_stats().payload_read;
        for (unsigned i = 0; i < 4; ++i)
        {
            update(i * 8_KiB + 4_KiB, 4_KiB, 91);
        }
        fs.sync();
        check(
            fs.staging_stats().packed_runs == 1 && fs.tree_stats().payload_read == payload,
            "a packed edit reread a shared source region"
        );
        for (unsigned i = 0; i < 64; ++i)
        {
            update(i * 128_KiB, 64_KiB, static_cast<std::uint8_t>(i + 23));
        }
        fs.sync();
        auto packed = fs.staging_stats();
        check(
            packed.packed_runs == 2 && packed.packed_ranges == 68 && !packed.filled
                && fs.read(ino, 0, expected.size()) == expected,
            "one 4 MiB publication preserves 64 disjoint gaps"
        );
        for (unsigned i = 0; i < 65; ++i)
        {
            update(1_MiB + i * 8_KiB, 4_KiB, 13);
        }
        fs.sync();
        check(
            fs.staging_stats().packed_ranges == packed.packed_ranges + 64 && fs.staging_stats().runs == packed.runs + 2,
            "the 65th disjoint write stays pending for the next publication"
        );
        // Split a dense 2 MiB region into alternating pages. A subsequent
        // splice touches 384 records and must stop at the verified prefix.
        for (unsigned i = 0; i < 256; ++i)
        {
            update(2_MiB + i * 8_KiB, 4_KiB, 81);
        }
        fs.sync();
        packed = fs.staging_stats();
        for (unsigned i = 0; i < 8; ++i)
        {
            for (unsigned j = 0; j < 3; ++j)
            {
                update(2_MiB + i * 256_KiB + j * 64_KiB, 64_KiB, 24);
            }
        }
        check(fs.collect(), "relocate old mappings under pending staged data");
        fs.sync();
        check(
            fs.staging_stats().packed_runs >= packed.packed_runs + 2 && !fs.staging_stats().dirty
                && fs.stats().live == expected.size() && fs.read(ino, 0, expected.size()) == expected,
            "bounded packed splice survives GC and a fragmented source"
        );
        media->online = false;
        array.checkpoint();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(fs.read(2, 0, expected.size()) == expected, "packed tree survives scratch loss and a missing mirror");
}

void cuts(bool packed, bool cache, bool crossing = false, bool cache_edits = false, bool fragmented = false)
{
    native_rig base({raid_layout::mirror, 2}, 4096);
    resize_zones(base, 64);
    // A 252 KiB file leaves a single writable page in the first zone.
    const byte_buffer before(crossing ? 252_KiB : 192_KiB, 1);
    auto after = before;
    std::fill_n(after.begin() + 68_KiB, 4096, 2);
    const auto prefix = after;
    if (crossing)
    {
        std::fill_n(after.begin() + 72_KiB, 4096, 2);
    }
    if (packed)
    {
        std::fill_n(after.begin() + 80_KiB, 4096, 3);
        std::fill_n(after.begin() + 136_KiB, 4096, 4);
    }
    {
        stripe_array array(base.metadata.create(), base.devices, 5, 4096);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", mode::format, 0, 3);
        fs.write(fs.create("file").ino, 0, before);
        if (fragmented)
        {
            // Keep the same bytes while forcing interior nodes, multiple
            // predecessor slots and reusable edges in the next packed edit.
            for (auto offset : {40_KiB, 96_KiB, 144_KiB})
            {
                fs.write(2, offset, byte_buffer(4_KiB, 1));
            }
            check(fs.extent_count(2) == 7, "fragmented split source");
        }
        fs.sync();
        array.checkpoint();
    }
    base.restart();
    bool synced = false;
    auto run = [&](native_rig& rig, std::optional<fault_plan> plan)
    {
        synced = false;
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", mode::mount);
        if (packed)
        {
            fs.enable_append_batching(true);
            fs.enable_staging(
                std::make_shared<memory_device>(
                    std::make_shared<media_image>("scratch", 1_MiB),
                    std::make_shared<simulation_scheduler>()
                ),
                cache_edits
            );
        }
        if (cache)
        {
            fs.configure_split_cache(4_KiB);
            check(fs.read(2, 0, before.size()) == before, "warm split proof fault image");
        }
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        fs.write(2, 68_KiB, byte_buffer(crossing ? 8_KiB : 4_KiB, 2));
        if (packed)
        {
            fs.write(2, 80_KiB, byte_buffer(4096, 3));
            fs.write(2, 136_KiB, byte_buffer(4096, 4));
        }
        fs.sync();
        check(
            !packed || (fs.staging_stats().packed_runs == (crossing ? 2U : 1U) && !fs.staging_stats().dirty),
            "packed split uses one publication per zone"
        );
        synced = true;
        check(!cache || fs.tree_stats().split_cache_hits == (packed ? 2U : 1U), "cached split bypassed hints");
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(base);
    auto events = run(control, {});
    check(events && synced, "extent split fault control");
    unsigned checks = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t i = 0; i < events; ++i)
        {
            native_rig live(base);
            bool cut = false;
            try
            {
                run(live, fault_plan{i, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            check(cut, "extent split fault fired");
            for (auto policy :
                 {power_cut_policy::drop_all, power_cut_policy::persist_all, power_cut_policy::random_subset})
            {
                auto image = live.fork(policy, i + 77);
                stripe_array array(checkpoint_store::assemble(image.metadata.devices, false), image.devices);
                shora_fs fs(array, "vol", mode::check);
                const auto bytes = fs.read(2, 0, before.size());
                check(
                    bytes == after || (!synced && (bytes == before || (crossing && bytes == prefix))),
                    "atomic tree split through checkpoint interruption"
                );
                ++checks;
            }
        }
    }
    std::cout << (packed ? "  packed tree" : "  tree") << " split recovery checks=" << checks << " sites=" << events
              << '\n';
}
} // namespace

void shorafs_tree_tests()
{
    namespace_keys(2);
    namespace_keys(3);
    deep_parent_walk();
    namespace_recovery();
    append_windows();
    four_members();
    large_extent(false);
    large_extent(true);
    split_steps();
    sparse_tree();
    walk_reuse();
    exhausted_split(false);
    exhausted_split(true);
    corruption();
    if (!per_request_durability)
    {
        writeback_capacity();
        writeback_reservations();
        direct_after_tier_loss();
        aligned_append_failure();
        append_window_cuts(2, true);
        append_window_cuts(4, true);
        append_window_cuts(3);
        append_window_cuts(8);
        cow_budget(true);
        cow_budget(false);
        packed_splice();
        for (bool cache : {false, true})
        {
            cuts(false, cache);
            cuts(true, cache);
        }
        cuts(true, false, true);
        cow_budget(false, true);
        packed_splice(true);
        cuts(true, false, true, true);
        cuts(true, true, false, true);
        cuts(true, false, false, true, true);
        cuts(true, false, false, false, true);
    }
}
} // namespace tau::shora::test
