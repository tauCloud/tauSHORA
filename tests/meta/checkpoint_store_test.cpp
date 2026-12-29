#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
static void fragmented_checkpoint_pages()
{
    test_rig rig({raid_layout::mirror, 2}, checkpoint_store::media_size + 512_KiB);
    auto store = rig.create();
    auto engine = std::make_shared<io::engine>(io::backend::simulated, 71);
    store.set_io(engine);
    std::vector<byte_buffer> payloads;
    std::vector<checkpoint_store::auxiliary_page> runs;
    for (unsigned i = 0; i < 41; ++i)
    {
        payloads.emplace_back(4_KiB, i + 1);
        runs.push_back({i * 8_KiB, payloads.back()});
    }
    store.write_verified_pages(runs);
    unsigned writes = 0;
    unsigned flushes = 0;
    unsigned reads = 0;
    for (const auto& e : engine->trace())
    {
        if (e.completion)
        {
            writes += e.op == io::opcode::write;
            flushes += e.op == io::opcode::flush;
            reads += e.op == io::opcode::read;
        }
        else if (e.op == io::opcode::flush)
        {
            check(writes == 82, "all queued checkpoint writes complete before the barrier");
        }
        else if (e.op == io::opcode::read)
        {
            check(flushes == 2, "verify only after both flushes");
        }
    }
    check(reads == 82, "verify even the short final batch on every member");
    for (const auto& disk : rig.media)
    {
        for (const auto& run : runs)
        {
            auto at = checkpoint_store::media_size + run.offset;
            check(std::ranges::equal(std::span(disk->bytes).subspan(at, 4_KiB), run.bytes), "durable run");
            check(disk->bytes[at + 4_KiB] == 0, "untouched gap between pages");
        }
    }
    rig.scheduler->plan = fault_plan{rig.scheduler->events + 65, fault_kind::io_error, 0};
    rejects([&] { store.write_verified_pages(runs); });
    check(!store.writable(), "a late queued I/O failure poisons publication");
}

// Reuse alternating old leaf slots, so the real checkpoint publisher has to
// persist a fragmented COW capture. No translated segment is ever allocated.
static void fragmented_publication(std::uint32_t target)
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 6);
    constexpr unsigned leaves = 384;
    std::vector<paged_index::index_payload> expected(leaves);
    {
        array_options options;
        options.io = std::make_shared<io::engine>(io::backend::simulated, 53);
        options.commit_interval = std::chrono::hours(1);
        options.checkpoint_run_target = target;
        unsigned early = 0;
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096, false, options);
        array.create_volume("volume", 1);
        auto lease = array.acquire_volume("volume");
        array.create_index("volume", "sparse", leaves * 64ULL, 639, lease);
        for (unsigned round = 0; round < 4; ++round)
        {
            std::vector<paged_index::index_change> changes;
            for (unsigned i = 0; i < leaves; ++i)
            {
                if (!round || (i + round) % 2 == 0)
                {
                    expected[i].fill(round + 1);
                    changes.push_back({i * 64ULL, expected[i]});
                }
            }
            for (auto left = std::span(changes); !left.empty();)
            {
                auto n = std::min<std::size_t>(left.size(), 32);
                array.index_apply("volume", "sparse", left.first(n), {}, lease);
                left = left.subspan(n);
                const auto before = array.concurrency_stats().full_checkpoints;
                array.tick();
                if (array.concurrency_stats().full_checkpoints != before)
                {
                    throw std::runtime_error("run target bypassed the commit timer");
                }
                // Exercise the run target below the normal half-free watermark.
                // Build the initial fragmented bitmap with full captures.
                if ((!round && changes.size() - left.size() <= 256)
                    || (round == 2 && changes.size() - left.size() <= 96))
                {
                    array.flush();
                }
                const auto after = array.concurrency_stats();
                if (after.full_checkpoints != before)
                {
                    ++early;
                    check(target && round >= 2, "a contiguous capture stays on the normal timer");
                    check(after.last_checkpoint_runs >= target, "fragmented overlay checkpointed early");
                    check(after.last_checkpoint_runs < target + 40, "overshoot limited to one test batch");
                    array.tick();
                    check(array.concurrency_stats().full_checkpoints == after.full_checkpoints, "clean tick is idle");
                }
            }
            array.checkpoint();
            const auto measured = array.concurrency_stats();
            const auto& t = measured.last_commit;
            const auto stages = measured.last_capture_ns + measured.last_barrier_ns + t.encode_ns + t.invalidate_ns
                                + t.prepare_ns + t.write_ns + t.flush_ns + t.verify_ns + t.certificate_ns;
            check(stages <= measured.last_checkpoint_ns && measured.last_publish_unix_ns, "publication time breakdown");
            check(t.span_bytes >= t.page_bytes, "fragmented page span");
            check(t.members && t.members->size() == 4, "one checkpoint sample per RAID10 slot");
            for (const auto& member : *t.members)
            {
                check(
                    member.flush_ns && member.certificate_ns && member.certificate_ns <= t.certificate_ns
                        && member.invalidate_ns <= t.invalidate_ns && member.flush_ns <= t.prepare_ns + t.flush_ns,
                    "member service stays in its publication phase"
                );
                const auto runs = measured.last_checkpoint_runs;
                check(!runs || (member.write_ns && member.verify_ns), "every member reports write and readback");
                check(member.queued_ops == (runs >= 16 ? 2 * runs + 1 : 0), "queued writes, barrier and reads");
                check(!member.queued_ops || member.queue_ns, "include time spent waiting for a queue");
            }
            if (measured.last_checkpoint_runs >= 16)
            {
                check(t.write_ns && t.flush_ns && t.verify_ns, "time each queued page phase");
                check(
                    t.write_submit_ns + t.write_wait_ns <= t.write_ns
                        && t.verify_submit_ns + t.verify_wait_ns <= t.verify_ns
                        && t.flush_submit_ns + t.flush_wait_ns <= t.flush_ns && t.max_window_ns
                        && t.max_window_ns <= std::max(t.write_ns, t.verify_ns),
                    "submission and completion waits stay inside their respective phases"
                );
            }
            else
            {
                check(
                    !t.write_ns && !t.flush_ns && !t.verify_ns && !t.max_window_ns && !t.write_submit_ns
                        && !t.write_wait_ns && !t.verify_submit_ns && !t.verify_wait_ns && !t.flush_submit_ns
                        && !t.flush_wait_ns,
                    "short commit clears old queued timings"
                );
            }
        }
        const auto previous = array.concurrency_stats().full_checkpoints;
        for (unsigned repeat = 0; repeat < 3; ++repeat)
        {
            std::vector<paged_index::index_change> hot;
            for (unsigned i = 0; i < 60; ++i)
            {
                expected[i].fill(10 + repeat);
                hot.push_back({i * 64ULL, expected[i]});
            }
            array.index_apply("volume", "sparse", hot, {}, lease);
            array.flush();
            check(array.concurrency_stats().full_checkpoints == previous, "compact overwrites stay in journal");
        }
        array.checkpoint();
        check((early > 0) == (target > 0), "early publication is opt in");
        const auto stats = array.concurrency_stats();
        check(stats.max_checkpoint_runs >= 32, "reuse fragments the checkpoint");
        check(stats.checkpoint_ns >= stats.max_checkpoint_ns, "checkpoint accounting");
        const auto trace = options.io->trace();
        const auto queued =
            std::ranges::count_if(trace, [](const auto& e) { return e.completion && e.op == io::opcode::read; });
        check(queued >= 128, "fragmented publication verifies via the member queues");
    }
    rig.restart();
    stripe_array reopened(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    for (unsigned i = 0; i < leaves; ++i)
    {
        check(reopened.index_get("sparse", i * 64ULL) == expected[i], "recover latest sparse leaf");
    }
    reopened.scrub();
}

// Contiguous COW pages can take a long time to write and verify even
// with just one extent. A page target can fold them at a normal flush.
static void contiguous_publication(std::uint32_t target)
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 6);
    std::array<paged_index::index_payload, 24> expected{};
    {
        array_options options;
        options.commit_interval = std::chrono::hours(1);
        options.checkpoint_page_target = target;
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096, false, options);
        array.create_volume("volume", 1);
        auto lease = array.acquire_volume("volume");
        array.create_index("volume", "dense", 64ULL * 64, 128, lease);
        const auto initial = array.concurrency_stats().full_checkpoints;
        for (unsigned batch = 0; batch < 3; ++batch)
        {
            std::vector<paged_index::index_change> changes;
            for (unsigned i = 8 * batch; i < 8 * (batch + 1); ++i)
            {
                expected[i].fill(i + 1);
                changes.push_back({i * 64ULL, expected[i]});
            }
            array.index_apply("volume", "dense", changes, {}, lease);
            array.tick();
            check(
                array.concurrency_stats().full_checkpoints == initial + (target && batch == 2),
                "a page target must not bypass the commit timer"
            );
            array.flush();
            check(
                array.concurrency_stats().full_checkpoints == initial + (target && batch >= 1),
                "only the second flush reached the page target"
            );
        }
        // Leave the final group in the journal for the recovery check.
    }
    rig.restart();
    stripe_array reopened(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    for (unsigned i = 0; i < expected.size(); ++i)
    {
        check(reopened.index_get("dense", i * 64ULL) == expected[i], "recover both checkpoint and later changes");
    }
    reopened.scrub();
}

// Retire pairs of adjacent leaves so the next capture needs several
// multi-page queued writes. A bad byte in a later constituent page on
// just one member must fence the certificate.
static void corrupt_merged_checkpoint()
{
    constexpr unsigned leaves = 384;
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    const auto disk = rig.metadata.media.front();
    auto bad = std::make_shared<parallel_metadata_device>(disk);
    rig.metadata.devices.front() = bad;
    {
        array_options options;
        options.io = std::make_shared<io::engine>(io::backend::simulated, 51);
        options.commit_interval = std::chrono::hours(1);
        stripe_array array(rig.metadata.create(), rig.devices, 5, 4096, false, options);
        array.create_volume("volume", 1);
        auto lease = array.acquire_volume("volume");
        array.create_index("volume", "dense", leaves * 64ULL, 639, lease);
        auto stage = [&](unsigned round)
        {
            std::vector<paged_index::index_change> changes;
            for (unsigned i = 0; i < leaves; ++i)
            {
                if (!round || i % 4 < 2)
                {
                    changes.push_back({i * 64ULL, index_value(round * leaves + i + 1)});
                }
            }
            array.index_apply("volume", "dense", changes, {}, lease);
        };
        stage(0);
        array.checkpoint();
        stage(1);
        array.checkpoint();
        stage(2);
        unsigned pairs = 0;
        bad->on_auxiliary_read = [&](auto offset, auto n)
        {
            if (n == 8_KiB && ++pairs == 33)
            {
                disk->bytes.at(offset + n - 1) ^= 1;
            }
        };
        rejects([&] { array.checkpoint(); });
        bad->on_auxiliary_read = {};
        check(pairs >= 33 && array.poisoned(), "corrupt merged page fences the publisher");
    }
    rig.restart();
    stripe_array cold(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    for (unsigned i = 0; i < leaves; ++i)
    {
        const auto previous = (i % 4 < 2 ? leaves : 0) + i + 1;
        check(cold.index_get("dense", i * 64ULL) == index_value(previous), "previous root survives");
    }
    cold.scrub();
}

void store_faults()
{
    corrupt_merged_checkpoint();
    fragmented_checkpoint_pages();
    fragmented_publication(0);
    fragmented_publication(32);
    contiguous_publication(0);
    contiguous_publication(16);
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
                    const auto& data = recovered.payload();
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
} // namespace tau::shora::test
