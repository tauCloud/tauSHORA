#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <random>

namespace tau::shora::test
{
using access_mode = shora_fs::mode;

static void legacy_format()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
    array.create_volume("vol", 2);
    {
        auto lease = array.acquire_volume("vol");
        array.create_index("vol", "fs/vol", 8192, 384, lease);
        encoder e;
        e.string("shoraFS");
        e.u32(1);
        e.string("vol");
        e.u64(1);
        e.u64(2);
        e.u32(0);
        auto empty = frame(e.bytes);
        check(empty.size() == 58 && crc32c(std::span(empty).first(54)) == 0x88732723U, "format 1 empty-root vector");
        byte_buffer bytes(4096);
        bytes.front() = 123;
        auto zone = array.report_volume_zone("vol", 0);
        array.write_volume("vol", 0, bytes, lease);
        array.flush();
        encoder v;
        v.u64(0);
        v.u64(zone.generation);
        v.u64(2);
        v.u32(0);
        v.u32(crc32c(bytes));
        paged_index::index_payload payload{};
        std::ranges::copy(v.bytes, payload.begin());
        std::array<paged_index::index_change, 1> changes{{{0, payload}}};
        e.bytes.resize(e.bytes.size() - 20);
        e.u64(2);
        e.u64(3);
        e.u32(1);
        e.u32(0);
        e.u64(2);
        e.u64(1);
        e.string("old");
        array.index_apply("vol", "fs/vol", changes, frame(e.bytes), lease);
        array.flush();
    }
    auto before = rig.metadata.scheduler->events;
    rejects([&] { shora_fs::bounded_reader old(array, "vol"); });
    shora_fs fs(array, "vol", access_mode::mount);
    check(!fs.writable() && fs.read(fs.lookup("old")->ino, 0, 2) == byte_buffer{123}, "read legacy file");
    rejects([&] { fs.mkdir("dir"); });
    rejects([&] { fs.truncate_zero(2); });
    check(before == rig.metadata.scheduler->events, "legacy mount is read-only");
}

static void namespace_capacity()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    const std::string long_name(255, 'n');
    {
        stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
        array.create_volume("vol", 3);
        rejects([&] { shora_fs bad(array, "vol", access_mode::format, 1); });
        shora_fs fs(array, "vol", access_mode::format, 32);
        auto a = fs.mkdir("a").ino;
        auto b = fs.mkdir("b").ino;
        auto c = fs.mkdir("c", a).ino;
        auto f = fs.create(long_name, c).ino;
        fs.write(f, 1, byte_buffer{42});
        rejects([&] { fs.rename("a", "loop", 1, c); });
        rejects([&] { fs.mkdir(long_name + "!", b); });
        rejects([&] { fs.rmdir("a"); });
        rejects([&] { fs.create("x", f); });
        rejects([&] { fs.unlink("c", a); });
        rejects([&] { fs.write(c, 0, byte_buffer{1}); });
        rejects([&] { fs.rename(long_name, "a", c, 1); });
        fs.mkdir("victim", b);
        fs.rename("c", "victim", a, b);
        fs.create("file", b);
        fs.rename(long_name, "file", c, b);
        fs.rename("file", long_name, b, c);
        check(
            fs.lookup("victim", b)->ino == c && fs.stat(c)->parent == b && fs.list(a).empty(),
            "move directory and child"
        );
        auto d = fs.mkdir("d", c).ino;
        for (unsigned i = 0; i < 128; ++i)
        {
            d = fs.mkdir("d", d).ino;
        }
        for (unsigned i = 0; i < 628; ++i)
        {
            fs.create("f" + std::to_string(i), d);
        }
        check(fs.list(d).size() == 628 && fs.entry_count() == 761, "metadata scales beyond the root context");
        // 761 inode records + 5 name continuations + 1 extent + one final inode.
        fs.create("last", d);
        rejects([&] { fs.create("overflow", d); });
        rejects([&] { fs.rename("last", long_name, d, d); });
        check(fs.lookup("last", d).has_value(), "metadata exhaustion keeps the old link");
        fs.unlink("last", d);
        fs.create("again", d);
        fs.sync();
        array.checkpoint();
    }
    rig.restart({0});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", access_mode::check);
    auto c = fs.lookup("victim", fs.lookup("b")->ino)->ino;
    auto d = c;
    for (unsigned i = 0; i < 129; ++i)
    {
        d = fs.lookup("d", d)->ino;
    }
    check(
        fs.list(d).size() == 629 && fs.lookup("again", d) && !fs.lookup("last", d),
        "deep directory and reused slot recover"
    );
    check(
        fs.read(fs.lookup(long_name, c)->ino, 0, 8) == byte_buffer({0, 42}),
        "long child survives directory moves and loss"
    );
}

static void extent_regression()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 8);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 512, 512, 0, 0}, 8);
    }
    rig.restart();
    byte_buffer expected(3_MiB + 123);
    std::mt19937 rng(40277); // NOLINT(bugprone-random-generator-seed) Reproducible oracle.
    for (auto& b : expected)
    {
        b = static_cast<std::uint8_t>(rng());
    }
    constexpr std::uint64_t far = (std::uint64_t{1} << 42) + 4095;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 6, 64_KiB);
        array.create_volume("vol", 5);
        shora_fs fs(array, "vol", access_mode::format);
        auto f = fs.create("dense").ino;
        fs.write(f, 0, expected);
        check(fs.extent_count(f) == 4 && fs.read(f, 0, expected.size()) == expected, "single large write across zones");
        fs.write(f, 4096, byte_buffer(4096, 0x91));
        std::fill_n(expected.begin() + 4096, 4096, 0x91);
        check(
            fs.extent_count(f) == 6 && fs.read(f, 0, expected.size()) == expected,
            "split interior extent into three"
        );
        auto sparse = fs.create("sparse").ino;
        fs.write(sparse, far, byte_buffer{31, 32, 33});
        check(
            fs.stat(sparse)->allocated == 8192 && fs.read(sparse, far - 2, 5) == byte_buffer({0, 0, 31, 32, 33}),
            "sparse 64-bit offset"
        );
        rejects([&] { fs.write(sparse, INT64_MAX, byte_buffer{1}); });
        rejects([&] { fs.truncate(sparse, UINT64_MAX); });
        auto packed = fs.create("packed").ino;
        for (unsigned i = 0; i < 12; ++i)
        {
            fs.write(packed, i * 4096ULL, byte_buffer(4096, static_cast<std::uint8_t>(i)));
        }
        check(fs.extent_count(packed) == 1, "coalesced append calls");
        for (unsigned i = 0; i < 180; ++i)
        {
            auto off = rng() % (3_MiB + 100);
            if (i % 9 == 8)
            {
                fs.truncate(f, off);
                expected.resize(off);
            }
            else
            {
                auto bytes = byte_buffer(rng() % 16384 + 1, static_cast<std::uint8_t>(rng()));
                fs.write(f, off, bytes);
                expected.resize(std::max<std::size_t>(expected.size(), off + bytes.size()));
                std::ranges::copy(bytes, std::span(expected).subspan(off).begin());
            }
            if (i % 10 == 0)
            {
                check(fs.read(f, 0, 4_MiB) == expected, "extent oracle after random resize or write");
            }
        }
        fs.sync();
        array.close();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", access_mode::check);
    check(fs.read(fs.lookup("dense")->ino, 0, 4_MiB) == expected, "extent oracle after loss");
    check(
        fs.read(fs.lookup("sparse")->ino, far - 1, 10) == byte_buffer({0, 31, 32, 33}),
        "4 TiB sparse tail after loss"
    );
}

// Alter the logical metadata and refresh the record CRC. The checker must
// also verify graph structure, ownership and disjoint live extents.
static void malformed_tree()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
    array.create_volume("vol", 2);
    {
        shora_fs fs(array, "vol", access_mode::format);
        fs.mkdir("dir");                              // slot 0
        auto ino = fs.create("data", 2).ino;          // slot 1
        fs.write(ino, 0, byte_buffer(4096, 0x32));    // slot 2
        fs.write(ino, 8192, byte_buffer(4096, 0x32)); // slot 3
        fs.sync();
    }
    auto malformed = [&](unsigned slot, unsigned offset, std::uint8_t value)
    {
        std::array<paged_index::index_change, 2> original{};
        byte_buffer bytes;
        for (unsigned i = 0; i < 2; ++i)
        {
            auto key = slot * 2ULL + i;
            auto v = array.index_get("fs/vol", key).value();
            original[i] = {key, v};
            bytes.insert(bytes.end(), v.begin(), v.end());
        }
        check(bytes.at(offset) != value, "corruption fixture must change the record");
        bytes.at(offset) = value;
        for (unsigned i = 0; i < 4; ++i)
        {
            bytes[60 + i] = static_cast<std::uint8_t>(slot >> (i * 8));
        }
        auto sum = crc32c(bytes);
        for (unsigned i = 0; i < 4; ++i)
        {
            bytes[60 + i] = static_cast<std::uint8_t>(sum >> (i * 8));
        }
        auto corrupt = original;
        for (std::size_t i = 0; i < 2; ++i)
        {
            std::ranges::copy(std::span(bytes).subspan(i * 32, 32), corrupt[i].value->begin());
        }
        auto lease = array.acquire_volume("vol");
        array.index_apply("vol", "fs/vol", corrupt, {}, lease);
        lease.reset();
        rejects([&] { shora_fs fs(array, "vol", access_mode::check); });
        lease = array.acquire_volume("vol");
        array.index_apply("vol", "fs/vol", original, {}, lease);
    };
    malformed(0, 17, 2);  // parent cycle
    malformed(1, 25, 1);  // inode chain cycle
    malformed(2, 45, 2);  // extent chain cycle
    malformed(3, 1, 2);   // wrong owner
    malformed(3, 10, 0);  // duplicate logical start
    malformed(3, 25, 0);  // physical alias with identical data
    malformed(3, 33, 99); // stale generation
    shora_fs clean(array, "vol", access_mode::check);
    check(clean.extent_count(3) == 2, "restored extent chain");
}

void shorafs_tests()
{
    malformed_tree();
    legacy_format();
    namespace_capacity();
    extent_regression();
    for (auto raid : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        native_rig rig({raid, 4}, 4096, 6);
        byte_buffer expected(4129, 0x45);
        {
            stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
            array.create_volume("vol", 3);
            {
                shora_fs fs(array, "vol", access_mode::format);
                const auto empty = array.index_context("fs/vol");
                check(
                    empty.size() == 66 && crc32c(std::span(empty).first(62)) == 0xe27c9df9U,
                    "format 2 empty-root vector"
                );
                rejects([&] { shora_fs busy(array, "vol", access_mode::mount); });
                rejects([&] { fs.create(".."); });
                rejects([&] { fs.create("lost/path"); });
                auto a = fs.create("temp").ino;
                rejects([&] { fs.create("temp"); });
                fs.write(a, 0, expected);
                fs.write(a, 4094, byte_buffer(12, 0x88));
                std::fill_n(expected.begin() + 4094, 12, 0x88);
                fs.write(a, expected.size(), byte_buffer(9, 7));
                expected.resize(expected.size() + 9, 7);
                check(
                    fs.read(a, 4087, 200) == byte_buffer(expected.begin() + 4087, expected.end()),
                    "partial overwrite across EOF"
                );
                fs.sync();
                auto old = fs.create("final").ino;
                fs.write(old, 0, byte_buffer(4300, 0xfb));
                fs.rename("temp", "final");
                rejects([&] { fs.read(old, 0, 1); });
                rejects([&] { fs.write(a, UINT64_MAX, byte_buffer(1)); });
                auto reused = fs.create("reuse").ino;
                check(
                    reused > old && fs.read(reused, 0, 10).empty(),
                    "reusing a directory slot never revives an inode"
                );
                fs.write(reused, 4099, byte_buffer{11});
                auto gap = byte_buffer(4100);
                gap.back() = 11;
                check(fs.read(reused, 0, 5000) == gap, "extension zero fills old data");
                fs.truncate_zero(reused);
                fs.write(reused, 1, byte_buffer{2});
                check(fs.read(reused, 0, 10) == byte_buffer({0, 2}), "truncate hides old bytes");
                fs.unlink("reuse");
                fs.sync();
            }
            rejects([&] { shora_fs again(array, "vol", access_mode::format); });
            array.close();
        }
        for (unsigned missing = 0; missing
                                   <= (raid == raid_layout::stripe  ? 0U
                                       : raid == raid_layout::raid6 ? 2U
                                                                    : 1U);
             ++missing)
        {
            rig.restart(
                missing == 2 ? std::set<unsigned>{0, 2}
                : missing    ? std::set<unsigned>{0}
                             : std::set<unsigned>{}
            );
            const auto before = rig.metadata.scheduler->events;
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
            shora_fs fs(array, "vol", access_mode::check);
            check(
                fs.list().size() == 1 && fs.lookup("final").value().ino == 2 && fs.read(2, 0, 1_MiB) == expected,
                "recover file after member loss"
            );
            rejects([&] { fs.unlink("final"); });
            rejects([&] { fs.write(2, 0, byte_buffer(1)); });
            check(rig.metadata.scheduler->events == before, "read-only checker never publishes");
        }
    }
    native_rig rig({raid_layout::mirror, 2}, 512, 5);
    stripe_array array(rig.metadata.create(), rig.devices, 3, 4096);
    array.create_volume("tiny", 2);
    {
        shora_fs fs(array, "tiny", access_mode::format);
        auto ino = fs.create("split").ino;
        const auto n = array.report_volume_zone("tiny", 0).capacity * 512;
        auto full = byte_buffer(n * 2, 0x3b);
        fs.write(ino, 0, full);
        fs.sync();
        rejects([&] { fs.write(ino, 0, byte_buffer(1)); });
        check(fs.read(ino, 0, full.size()) == full, "cross-zone transaction and ENOSPC preserve data");
    }
    {
        auto lease = array.acquire_volume("tiny");
        auto mapping = array.index_get("fs/tiny", 0).value();
        auto bad = mapping;
        bad.back() ^= 1;
        std::array<paged_index::index_change, 1> altered{{{0, bad}}};
        array.index_apply("tiny", "fs/tiny", altered, {}, lease);
        lease.reset();
        rejects([&] { shora_fs corrupt(array, "tiny", access_mode::check); });
        lease = array.acquire_volume("tiny");
        altered[0].value = mapping;
        array.index_apply("tiny", "fs/tiny", altered, {}, lease);
    }
    array.manage_volume("tiny", 0, zone_op::reset);
    rejects([&] { shora_fs stale(array, "tiny", access_mode::check); });
}

static void replacement_cuts(bool split)
{
    native_rig base({raid_layout::mirror, 2}, 4096, 5);
    const byte_buffer old(8193, 0x31);
    // A full zone of new data cannot fit after the two original files.
    // Exercise the separate data flush before publishing a multi-zone edit.
    const byte_buffer replacement(split ? 28 * 4096 - 1 : 8193, 0x82);
    const byte_buffer victim(23, 0xa5);
    {
        stripe_array array(base.metadata.create(), base.devices, 3, 4096);
        array.create_volume("vol", 2);
        shora_fs fs(array, "vol", access_mode::format);
        fs.write(fs.create("new").ino, 0, old);
        fs.write(fs.create("target").ino, 0, victim);
        fs.sync();
        array.close();
    }
    auto exercise = [&](native_rig& rig, unsigned& ack, std::optional<fault_plan> plan)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", access_mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        fs.write(2, 0, replacement);
        const auto second = array.report_volume_zone("vol", 1);
        check((second.wp > second.start) == split, "replacement uses the expected number of zones");
        fs.sync();
        ack = 1;
        fs.rename("new", "target");
        fs.sync();
        ack = 2;
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(base);
    unsigned ack = 0;
    auto events = exercise(control, ack, {});
    check(events && ack == 2, "both barriers completed");
    unsigned cases = 0;
    unsigned degraded = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t point = 0; point < events; ++point)
        {
            native_rig live(base);
            ack = 0;
            bool fired = false;
            try
            {
                exercise(live, ack, fault_plan{point, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "filesystem fault fired");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto rig = live.fork(policy, point + 3);
                stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                shora_fs fs(array, "vol", access_mode::check);
                auto source = fs.lookup("new");
                auto target = fs.lookup("target");
                check(
                    target
                        && (source ? source->ino == 2 && target->ino == 3 && fs.list().size() == 2
                                   : target->ino == 2 && fs.list().size() == 1),
                    "atomic replacement during crash recovery"
                );
                auto data = fs.read(2, 0, 1_MiB);
                check(data == replacement || (!ack && data == old), "file fsync witness and atomic contents");
                if (source)
                {
                    check(ack < 2 && fs.read(3, 0, 1_MiB) == victim, "rename never reverts after directory fsync");
                }
                ++cases;
                if (ack == 2)
                {
                    // Check each possible survivor after a completed directory sync,
                    // including cuts in the following checkpoint publication.
                    for (unsigned missing : {0U, 1U})
                    {
                        rig.restart({missing});
                        stripe_array survivor(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                        shora_fs check_fs(survivor, "vol", access_mode::check);
                        check(
                            check_fs.list().size() == 1 && check_fs.lookup("target").value().ino == 2
                                && check_fs.read(2, 0, 1_MiB) == replacement,
                            "directory sync survives checkpoint cut plus loss"
                        );
                        ++degraded;
                    }
                }
            }
        }
    }
    check(degraded > 0, "member loss after directory sync exercised");
    std::cout << "  shoraFS " << (split ? "cross-zone" : "single-zone") << " recovery cases=" << cases
              << " degraded=" << degraded << " sites=" << events << '\n';
}

// Cross the 1 MiB I/O boundary, atomically replace a directory, then clip
// and re-extend a partially retained extent. Each barrier has its own witness.
static void tree_cuts()
{
    native_rig base({raid_layout::mirror, 2}, 4096, 6);
    for (auto& m : base.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 256, 256, 0, 0}, 6);
    }
    base.restart();
    const std::string name(255, 'f');
    const byte_buffer old(16384, 0x33);
    const byte_buffer update(1_MiB + 21, 0x55);
    auto full = old;
    full.resize(4096);
    full.insert(full.end(), update.begin(), update.end());
    auto clipped = full;
    clipped.resize(4101);
    auto grown = clipped;
    grown.resize(8192);
    {
        stripe_array array(base.metadata.create(), base.devices, 4, 64_KiB);
        array.create_volume("vol", 3);
        shora_fs fs(array, "vol", access_mode::format);
        fs.mkdir("src");                          // 2
        fs.mkdir("dst");                          // 3
        fs.mkdir("tree", 2);                      // 4
        fs.mkdir("tree", 3);                      // 5
        fs.write(fs.create(name, 4).ino, 0, old); // 6
        for (unsigned i = 0; i < 40; ++i)
        {
            fs.create("s" + std::to_string(i), 4);
        }
        fs.sync();
        array.close();
    }
    auto exercise = [&](native_rig& rig, unsigned& ack, std::optional<fault_plan> plan)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", access_mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        fs.write(6, 4096, update);
        fs.sync();
        ack = 1;
        fs.rename("tree", "tree", 2, 3);
        fs.sync();
        ack = 2;
        fs.truncate(6, 4101);
        fs.truncate(6, 8192);
        // Reuse retired metadata slots while an older root is still durable.
        fs.create("reused", 4);
        fs.sync();
        ack = 3;
        array.checkpoint();
        return scheduler.events - start;
    };
    auto verify = [&](native_rig& rig, unsigned ack)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
        shora_fs fs(array, "vol", access_mode::check);
        auto src = fs.lookup("tree", 2);
        auto dst = fs.lookup("tree", 3);
        auto data = fs.read(6, 0, 2_MiB);
        bool reused = fs.lookup("reused", 4).has_value();
        check(
            dst && (src ? src->ino == 4 && dst->ino == 5 && fs.list(5).empty() : dst->ino == 4 && !fs.stat(5)),
            "directory replacement is indivisible"
        );
        check(
            fs.lookup(name, 4).value().ino == 6 && fs.list(4).size() == 41U + reused,
            "all children remain reachable"
        );
        check(
            (!ack && data == old) || (ack < 3 && data == full) || (ack == 2 && data == clipped)
                || (ack >= 2 && data == grown),
            "large extent and truncate barriers"
        );
        check((ack < 2 || !src) && (ack < 3 || reused) && (!reused || data == grown), "directory sync and slot reuse");
    };
    native_rig control(base);
    unsigned ack = 0;
    const auto events = exercise(control, ack, {});
    check(ack == 3 && events > 0, "tree cut control");
    unsigned cases = 0;
    unsigned degraded = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t point = 0; point < events; ++point)
        {
            native_rig live(base);
            ack = 0;
            bool fired = false;
            try
            {
                exercise(live, ack, fault_plan{point, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "tree fault fired");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto rig = live.fork(policy, point + 37);
                verify(rig, ack);
                ++cases;
                if (ack == 3)
                {
                    for (unsigned missing : {0U, 1U})
                    {
                        rig.restart({missing});
                        verify(rig, ack);
                        ++degraded;
                    }
                }
            }
        }
    }
    check(degraded > 0, "tree recovery after loss exercised");
    std::cout << "  shoraFS tree recovery cases=" << cases << " degraded=" << degraded << " sites=" << events << '\n';
}

void shorafs_cut_tests()
{
    replacement_cuts(false);
    replacement_cuts(true);
    tree_cuts();
}
} // namespace tau::shora::test
