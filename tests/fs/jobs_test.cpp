#include <tau/shora/fs/jobs.hpp>
#include <tau/shora/fs/maintenance.hpp>
#include "../../apps/shorafs/fair_requests.hpp"
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <atomic>
#include <future>

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using kind = fs_job_status::kind;
using namespace std::chrono_literals;

struct mounted_rig
{
    v9_rig rig;
    std::unique_ptr<stripe_array> array;
    std::unique_ptr<shora_fs> mount;
    std::uint64_t ino;
    std::shared_ptr<memory_device> stage;
    byte_buffer expected = byte_buffer(512_KiB, 0xa4);

    explicit mounted_rig(raid_layout layout, bool legacy = false)
        : rig({layout, 4}, 16, 64_MiB, {4096, 512, 512, 0, 0})
        , array(
              legacy ? std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 12, 64_KiB)
                     : rig.create(12, 64_KiB)
          )
    {
        array->create_volume("files", 10);
        array->create_volume("other", 2);
        mount = std::make_unique<shora_fs>(*array, "files", mode::format, 384, 3);
        mount->configure_cache(0, false);
        if (!per_request_durability)
        {
            stage = std::make_shared<memory_device>(
                std::make_shared<media_image>("scratch", 1_MiB),
                std::make_shared<simulation_scheduler>()
            );
            mount->enable_staging(stage);
            mount->enable_append_batching(true);
        }
        ino = mount->create("live").ino;
        mount->write(ino, 0, expected);
        mount->sync();
        rig.add_replacement(0);
    }

    void update(std::size_t offset, std::uint8_t fill)
    {
        const byte_buffer page(4_KiB, fill);
        mount->write(ino, offset, page);
        std::ranges::copy(page, expected.begin() + offset);
    }
};

void finish(shora_fs& fs)
{
    fs_jobs jobs(fs);
    for (unsigned i = 0; i < 256; ++i)
    {
        if (jobs.step(64_KiB))
        {
            check(jobs.status().type == kind::idle && jobs.status().writable, "job did not return to idle");
            return;
        }
    }
    check(false, "mounted job failed to converge");
}

void restore(v9_rig copy, const mounted_rig& r, kind type, bool paused, bool remove_old = false)
{
    if (remove_old)
    {
        copy.restart({0});
    }
    auto a = copy.open();
    for (unsigned i = 0; !fs_jobs::prepare_mount_step(*a, "files", 64_KiB); ++i)
    {
        require(i < 128, errc::resource, "membership not ready");
    }
    shora_fs fs(*a, "files", mode::mount);
    fs_jobs jobs(fs);
    check(jobs.status().type == type && jobs.status().paused == paused, "wrong job after restart");
    check(fs.read(r.ino, 0, r.expected.size()) == r.expected, "recovered bytes diverged");
    if (paused)
    {
        check(!jobs.step(), "paused job advanced across restart");
        jobs.pause(false);
    }
    finish(fs);
    fs.write(r.ino, 0, byte_buffer(4_KiB, 0xd8));
    fs.sync();
    a->scrub();
    check(a->redundancy_restored(), "incomplete redundancy after restart");
}

void replacement(raid_layout layout)
{
    mounted_rig r(layout);
    auto& fs = *r.mount;
    fs_jobs jobs(fs);
    fs_maintenance owner(fs);
    {
        auto lock = owner.acquire();
        auto other = r.array->acquire_volume("other");
        rejects([&] { jobs.begin_replacement(r.rig.replacements); });
        other.reset();
        rejects([&] { jobs.begin_replacement({}); });
        check(jobs.status().writable && jobs.step(), "admission error fenced a healthy mount");
        r.update(0, 0x79);
        check(per_request_durability || fs.staging_stats().dirty == 4_KiB, "no staged write before replacement");
        const auto gone = fs.create("gone").ino;
        fs.unlink("gone", shora_fs::root, true);
        jobs.begin_replacement(r.rig.replacements);
        try
        {
            fs.reclaim(gone);
            check(false, "reclaim during enrollment succeeded");
        }
        catch (const error& e)
        {
            check(e.code == errc::resource && fs.orphans().size() == 1, "reclaim refused");
        }
        check(!fs.staging_stats().dirty && jobs.status().enrolling && !jobs.status().writable, "write gate failed");
        if (r.stage)
        {
            r.stage->power_cut();
        }
        rejects([&] { jobs.pause(true); });
        rejects([&] { jobs.begin_scrub(); });
        rejects([&] { jobs.step(16_MiB + 1); });
        rejects([&] { jobs.wait_writable(lock, 0ms); });
        rejects([&] { fs.create("forbidden"); });
        rejects([&] { fs.write(r.ino, 0, byte_buffer(4_KiB, 7)); });
        rejects([&] { fs.write(r.ino, r.expected.size(), byte_buffer(128_KiB, 7)); });
        fs.touch_access(r.ino);
        check(!fs.maintain() && !fs.staging_stats().dirty, "background mutation during enrollment");
        restore(r.rig.fork(power_cut_policy::drop_all), r, kind::rebuild, false);
    }
    std::promise<void> entered;
    auto writer = std::async(
        std::launch::async,
        [&]
        {
            auto lock = owner.acquire();
            entered.set_value();
            fs_jobs(fs).wait_writable(lock);
            r.update(4_KiB, 0xce);
            fs.sync();
        }
    );
    entered.get_future().get();
    for (unsigned i = 0;; ++i)
    {
        auto lock = owner.acquire();
        if (!jobs.status().enrolling)
        {
            break;
        }
        require(i < 128, errc::resource, "stalled enrollment");
        check(fs.read(r.ino, 0, r.expected.size()) == r.expected, "enrollment read changed data");
        check(!jobs.step(64_KiB), "job terminated during enrollment");
    }
    writer.get();
    {
        auto lock = owner.acquire();
        check(jobs.status().writable && jobs.status().type == kind::rebuild, "writes blocked until final copy");
        rejects([&] { jobs.cancel_scrub(); });
        jobs.pause(true);
        check(!jobs.step(), "rebuild pause ignored");
        restore(r.rig.fork(power_cut_policy::drop_all), r, kind::rebuild, true, true);
        jobs.pause(false);
    }
    bool copied = false;
    for (unsigned i = 0; i < 256; ++i)
    {
        auto lock = owner.acquire();
        if (i < 8)
        {
            r.update((i + 2) * 4_KiB, static_cast<std::uint8_t>(i + 1));
            fs.sync();
        }
        check(fs.read(r.ino, 0, r.expected.size()) == r.expected, "live rebuild lost foreground updates");
        if (jobs.step(64_KiB))
        {
            break;
        }
        if (!copied && jobs.status().copied_bytes)
        {
            copied = true;
            restore(r.rig.fork(power_cut_policy::random_subset, 47), r, kind::rebuild, false, true);
        }
    }
    auto lock = owner.acquire();
    check(copied && jobs.status().type == kind::idle, "missing copy or final publication");
    restore(r.rig.fork(power_cut_policy::drop_all), r, kind::idle, false, true);
}

void scrub(raid_layout layout)
{
    mounted_rig r(layout);
    auto& fs = *r.mount;
    fs_jobs jobs(fs);
    if (layout == raid_layout::stripe)
    {
        rejects([&] { jobs.begin_replacement(r.rig.replacements); });
    }
    r.update(0, 0x18);
    const byte_buffer append(128_KiB, 0x37);
    fs.write(r.ino, r.expected.size(), append);
    r.expected.insert(r.expected.end(), append.begin(), append.end());
    jobs.begin_scrub();
    rejects([&] { jobs.begin_replacement(r.rig.replacements); });
    jobs.pause(true);
    check(!jobs.step(), "scrub pause ignored");
    restore(r.rig.fork(power_cut_policy::drop_all), r, kind::scrub, true);
    jobs.cancel_scrub();
    restore(r.rig.fork(power_cut_policy::drop_all), r, kind::idle, false);
    rejects([&] { jobs.pause(false); });
    jobs.begin_scrub();
    for (unsigned i = 0; i < 8; ++i)
    {
        r.update(i * 4_KiB, static_cast<std::uint8_t>(i + 1));
        fs.sync();
        check(fs.read(r.ino, 0, r.expected.size()) == r.expected, "scrub lost foreground writes");
        if (jobs.step(64_KiB))
        {
            break;
        }
    }
    finish(fs);
    restore(r.rig.fork(power_cut_policy::drop_all), r, kind::idle, false);
}

// Cancel a middle waiter and the tail while the head is blocked on
// maintenance. A new arrival must join the surviving tail, and a failed
// acquisition must also pass its turn.
void fair_admission(bool fail_first)
{
    struct guard
    {
        std::mutex mutex;
        bool fail = false;

        std::unique_lock<std::mutex> acquire()
        {
            std::unique_lock lock(mutex);
            if (std::exchange(fail, false))
            {
                throw error(errc::io, "injected maintenance failure");
            }
            return lock;
        }
    } owner;

    cli::fair_requests queue;
    std::atomic<bool> cancel = false;
    std::vector<unsigned> order;
    std::array<std::future<int>, 6> tasks;
    auto blocked = owner.acquire();
    owner.fail = fail_first;
    bool queued = true;
    bool canceled = false;
    for (unsigned i = 0; i < tasks.size(); ++i)
    {
        if (i == 5)
        {
            cancel = true;
            canceled = tasks[2].wait_for(5s) == std::future_status::ready
                       && tasks[4].wait_for(5s) == std::future_status::ready && queue.pending() == 3;
        }
        tasks[i] = std::async(
            std::launch::async,
            [&, i]
            {
                try
                {
                    auto guard = queue.acquire(owner, [&] { return (i == 2 || i == 4) && cancel.load(); });
                    if (!guard.owns_lock())
                    {
                        return 1;
                    }
                    order.push_back(i);
                    return 0;
                }
                catch (const error& e)
                {
                    if (e.code != errc::io)
                    {
                        throw;
                    }
                    return 2;
                }
            }
        );
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        const auto count = i == 5 ? 4 : i + 1;
        while (queue.pending() != count && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(1ms);
        }
        queued = queued && queue.pending() == count;
    }
    blocked.unlock();
    for (unsigned i = 0; i < tasks.size(); ++i)
    {
        const int expected = i == 2 || i == 4 ? 1 : (i == 0 && fail_first ? 2 : 0);
        check(tasks[i].get() == expected, "unexpected queue result");
    }
    check(
        queued && canceled && !queue.pending() && queue.peak() == 5,
        "canceling a queued callback must not wait for maintenance"
    );
    check(
        order == (fail_first ? std::vector<unsigned>{1, 3, 5} : std::vector<unsigned>{0, 1, 3, 5}),
        "survivors retain arrival order"
    );
    check(!queue.acquire(owner, [] { return true; }).owns_lock(), "canceled head took ownership");
    rejects([&] { (void)queue.acquire(owner, []() -> bool { throw error(errc::io, "interruption probe failed"); }); });
    auto lock = queue.acquire(owner, [] { return false; });
    check(lock.owns_lock() && !queue.pending(), "admitted callback retained its turn");
}

void adaptive_admission(bool expired)
{
    struct guard
    {
        std::mutex mutex;

        std::unique_lock<std::mutex> acquire()
        {
            return std::unique_lock(mutex);
        }
    } owner;

    // Stretch the open window so the fast path needs no timing race.
    cli::fair_requests queue(expired ? cli::fair_requests::poll : 1h);
    std::promise<void> arrived;
    std::promise<void> resume;
    std::promise<void> probed;
    const auto never = [] { return false; };
    auto head = std::async(
        std::launch::async,
        [&]
        {
            auto turn = queue.acquire(
                owner,
                never,
                [&]
                {
                    arrived.set_value();
                    resume.get_future().wait();
                }
            );
            return turn.owns_lock();
        }
    );
    arrived.get_future().wait();
    if (expired)
    {
        std::this_thread::sleep_for(2 * cli::fair_requests::poll);
    }
    auto next = std::async(
        std::launch::async,
        [&]
        {
            const bool canceled = !queue.acquire(owner, [] { return true; }).owns_lock();
            bool failed = false;
            try
            {
                (void)queue.acquire(owner, []() -> bool { throw error(errc::io, "interrupt probe failed"); });
            }
            catch (const error& e)
            {
                failed = e.code == errc::io;
            }
            probed.set_value();
            auto turn = queue.acquire(owner, never);
            return canceled && failed && turn.owns_lock();
        }
    );
    const bool probes = probed.get_future().wait_for(5s) == std::future_status::ready;
    const bool early = next.wait_for(expired ? 0ms : 5s) == std::future_status::ready;
    resume.set_value();
    check(probes && head.get() && next.get() && !queue.pending(), "adaptive cancellation or handoff failed");
    check(early != expired && queue.passes() == (expired ? 0u : 3u), "wrong adaptive admission window");
}

// Foreground requests waiting for the enrollment fence must release
// ownership and be woken by either a failure or a mount shutdown.
void interrupt(bool shutdown, fault_kind fault, bool fair = false, std::chrono::milliseconds grace = {})
{
    cli::fair_requests queue(grace);
    mounted_rig r(raid_layout::raid5);
    auto& fs = *r.mount;
    fs_maintenance owner(fs);
    fs_jobs jobs(fs);
    {
        auto lock = owner.acquire();
        r.update(0, 0x82);
        jobs.begin_replacement(r.rig.replacements);
    }
    std::promise<void> waiting;
    auto waiter = std::async(
        std::launch::async,
        [&]
        {
            auto lock = fair ? queue.acquire(owner, [] { return false; }) : owner.acquire();
            waiting.set_value();
            try
            {
                fs_jobs(fs).wait_writable(lock);
                return false;
            }
            catch (const error& e)
            {
                return e.code == (shutdown ? errc::unavailable : errc::io) && lock.owns_lock();
            }
        }
    );
    waiting.get_future().get();
    if (fair)
    {
        auto read = queue.acquire(owner, [] { return false; });
        check(
            !queue.pending() && jobs.status().enrolling && fs.read(r.ino, 0, r.expected.size()) == r.expected,
            "a waiting writer must release both FIFO admission and filesystem ownership"
        );
    }
    {
        auto lock = owner.acquire();
        if (shutdown)
        {
            fs_jobs(fs).stop_waiters();
        }
        else
        {
            auto& scheduler = *r.rig.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events, fault, 511};
            bool interrupted = false;
            try
            {
                jobs.step(64_KiB);
            }
            catch (const power_cut_event&)
            {
                interrupted = fault != fault_kind::io_error;
            }
            catch (const error& e)
            {
                interrupted = fault == fault_kind::io_error && e.code == errc::io;
            }
            check(interrupted && jobs.status().failed && !jobs.status().writable, "enrollment interruption unnoticed");
            rejects([&] { fs.write(r.ino, 0, byte_buffer(4_KiB, 1)); });
            rejects([&] { fs.sync(); });
            rejects([&] { jobs.step(); });
        }
    }
    check(waiter.get(), "foreground waiter missed failure or shutdown");
    auto lock = owner.acquire();
    restore(r.rig.fork(power_cut_policy::prefix, 29), r, kind::rebuild, false);
}

void fault_after_admission(bool rebuild)
{
    mounted_rig r(raid_layout::raid6);
    auto& fs = *r.mount;
    fs_jobs jobs(fs);
    if (rebuild)
    {
        jobs.begin_replacement(r.rig.replacements);
        for (unsigned i = 0; jobs.status().enrolling; ++i)
        {
            require(i < 128, errc::resource, "stalled enrollment before fault");
            jobs.step(64_KiB);
        }
    }
    else
    {
        jobs.begin_scrub();
    }
    r.update(4_KiB, 0xc1);
    fs.sync();
    // Inject at the next mutating event, either a target write or the
    // next durable scrub publication after a few verification-only steps.
    auto& scheduler = *r.rig.metadata.scheduler;
    scheduler.plan = fault_plan{scheduler.events, fault_kind::torn, 1023};
    bool interrupted = false;
    try
    {
        finish(fs);
    }
    catch (const power_cut_event&)
    {
        interrupted = true;
    }
    check(interrupted && jobs.status().failed, "missing interrupted publication");
    rejects([&] { fs.write(r.ino, 0, byte_buffer(4_KiB, 9)); });
    restore(r.rig.fork(power_cut_policy::random_subset, 64), r, rebuild ? kind::rebuild : kind::scrub, false, rebuild);
}

void stage_loss()
{
    if (per_request_durability)
    {
        return;
    }
    mounted_rig r(raid_layout::raid10);
    auto& fs = *r.mount;
    fs_jobs jobs(fs);
    auto alias = r.rig.replacements;
    alias.at(0).metadata = r.stage;
    rejects([&] { jobs.begin_replacement(alias); });
    r.update(0, 0x22);
    r.stage->power_cut();
    rejects([&] { jobs.begin_replacement(r.rig.replacements); });
    rejects([&] { jobs.begin_scrub(); });
    check(jobs.status().type == kind::idle && fs.staging_stats().dirty == 4_KiB, "lost page incorrectly retired");
    check(!r.rig.metadata.simulated.back()->write_bytes, "scratch failure enrolled the new member");
    auto copy = r.rig.fork(power_cut_policy::drop_all);
    auto a = copy.open();
    shora_fs clean(*a, "files", mode::check);
    fs_jobs readonly(clean);
    rejects([&] { readonly.begin_scrub(); });
    rejects([&] { readonly.begin_replacement(copy.replacements); });
    rejects([&] { readonly.step(); });
    check(clean.read(r.ino, 0, 4_KiB) == byte_buffer(4_KiB, 0xa4), "unsynced data unexpectedly published");
}

// A separate maintenance thread gets exactly one quantum between fsyncs.
// Keep issuing overlapping payload and namespace operations, including
// append-window writes, until the job finishes. No idle window is required.
void interleave(bool rebuild, bool legacy)
{
    mounted_rig r(raid_layout::raid10, legacy);
    auto& fs = *r.mount;
    fs_jobs jobs(fs);
    fs_maintenance owner(fs);
    {
        auto lock = owner.acquire();
        if (rebuild)
        {
            jobs.begin_replacement(r.rig.replacements);
            for (unsigned i = 0; jobs.status().enrolling; ++i)
            {
                require(i < 128, errc::resource, "interleaved job failed enrollment");
                jobs.step(64_KiB);
            }
        }
        else
        {
            jobs.begin_scrub();
        }
    }
    std::condition_variable_any changed;
    bool work = false;
    bool done = false;
    std::exception_ptr failed;
    std::jthread worker(
        [&](std::stop_token stop)
        {
            auto lock = owner.acquire();
            try
            {
                while (!done)
                {
                    changed.wait(lock, stop, [&] { return work; });
                    if (stop.stop_requested())
                    {
                        return;
                    }
                    if (work)
                    {
                        done = fs_jobs(fs).step(64_KiB);
                        work = false;
                        changed.notify_all();
                    }
                }
            }
            catch (...)
            {
                failed = std::current_exception();
                changed.notify_all();
            }
        }
    );
    for (unsigned i = 0; i < 128; ++i)
    {
        auto lock = owner.acquire();
        jobs.wait_writable(lock);
        r.update(4_KiB * (i % 4), static_cast<std::uint8_t>(i + 5));
        if (i < 6)
        {
            byte_buffer append(128_KiB, static_cast<std::uint8_t>(i));
            fs.write(r.ino, r.expected.size(), append);
            r.expected.insert(r.expected.end(), append.begin(), append.end());
        }
        fs.create("transient");
        fs.rename("transient", "deleted");
        fs.unlink("deleted");
        fs.sync();
        check(fs.read(r.ino, 0, r.expected.size()) == r.expected, "foreground saw stale data between slices");
        work = true;
        changed.notify_all();
        require(changed.wait_for(lock, 5s, [&] { return !work || failed; }), errc::resource, "worker stalled");
        if (failed)
        {
            std::rethrow_exception(failed);
        }
        if (done)
        {
            check(i >= 3, "job did not interleave with enough writes");
            break;
        }
    }
    auto lock = owner.acquire();
    check(done, "sustained foreground traffic starved native job");
    restore(r.rig.fork(power_cut_policy::drop_all), r, kind::idle, false, rebuild);
}

// Missing at boot: native enrollment must be explicit. An offline pause
// between roster adoption and index repair must survive the writable mount.
void degraded_boot()
{
    v9_rig rig({raid_layout::raid5, 4}, 16, 64_MiB, {4096, 512, 512, 0, 0});
    const byte_buffer data(256_KiB, 0xb2);
    {
        auto array = rig.create(12, 64_KiB);
        array->create_volume("files", 12);
        shora_fs fs(*array, "files", mode::format, 384, 3);
        fs.write(fs.create("probe").ino, 0, data);
        fs.sync();
    }
    rig.restart({0});
    {
        auto array = rig.open();
        rejects([&] { fs_jobs::prepare_mount_step(*array, "files"); });
        rig.add_replacement(0);
        array->begin_replacement(rig.replacements);
        for (unsigned i = 0; array->group_info().members.size() != 4; ++i)
        {
            require(i < 128, errc::resource, "native replacement enrollment stalled");
            array->step_rebuild();
        }
        check(!array->index_writable("fs/files"), "test missed index enrollment");
        array->pause_rebuild(true);
    }
    rig.restart({0});
    auto array = rig.open();
    rejects([&] { fs_jobs::prepare_mount_step(*array, "missing"); });
    bool split = false;
    for (unsigned i = 0; !fs_jobs::prepare_mount_step(*array, "files"); ++i)
    {
        require(i < 128, errc::resource, "index recovery stalled");
        if (!split && array->index_writable("fs/files") && !array->writable())
        {
            rejects([&] { shora_fs premature(*array, "files", mode::mount); });
            split = true;
        }
    }
    check(split, "test missed split index enrollment");
    shora_fs fs(*array, "files", mode::mount);
    fs_jobs jobs(fs);
    check(jobs.status().paused && jobs.status().writable, "mount preparation lost the offline pause");
    const auto probe = fs.lookup("probe");
    check(probe && fs.read(probe->ino, 0, data.size()) == data, "degraded startup lost file");
    jobs.pause(false);
    finish(fs);
    array->scrub();
}
} // namespace

void shorafs_job_tests()
{
    replacement(raid_layout::raid10);
    replacement(raid_layout::raid5);
    replacement(raid_layout::raid6);
    scrub(raid_layout::stripe);
    scrub(raid_layout::raid5);
    fair_admission(false);
    fair_admission(true);
    adaptive_admission(false);
    adaptive_admission(true);
    interrupt(true, fault_kind::io_error, true, cli::fair_requests::poll);
    interrupt(true, fault_kind::io_error, true);
    interrupt(false, fault_kind::io_error, true);
    interrupt(true, fault_kind::io_error);
    for (auto kind : {fault_kind::io_error, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        interrupt(false, kind);
    }
    fault_after_admission(true);
    fault_after_admission(false);
    stage_loss();
    degraded_boot();
    for (auto legacy : {true, false})
    {
        interleave(true, legacy);
        interleave(false, legacy);
    }
}
} // namespace tau::shora::test
