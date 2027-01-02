#include "../../apps/shorafs/fair_requests.hpp"
#include "../../apps/shorafs/receive_gap.hpp"
#include "../../apps/shorafs/request_stats.hpp"
#include "../support/cases.hpp"
#include "../support/harness.hpp"

#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace tau::shora::test
{
namespace
{
using cli::request_op;
using cli::request_stats;
using cli::request_timer;

std::string summary(const request_stats& stats)
{
    std::ostringstream out;
    stats.append(out);
    return out.str() + ",";
}

void expect(const std::string& json, const std::string& key, std::int64_t value)
{
    const auto pair = ",\"request_" + key + "\":" + std::to_string(value) + ",";
    check(json.find(pair) != std::string::npos, "incorrect request metric");
}

void transport_counts()
{
    request_stats stats;
    cli::request_sample ring{10, 11, 12, 12, 18};
    ring.uring = true;
    stats.record(request_op::read, ring);
    stats.record(request_op::read, {20, 21, 22, 22, 41});
    stats.record(request_op::sync, {30, 31, 32, 32, 34});
    stats.record(request_op::sync, ring);
    stats.record(request_op::other, ring);
    check(summary(stats).find("uring") == std::string::npos, "transport leaked into the default report");
    std::ostringstream out;
    stats.append(out, true);
    const auto json = out.str() + ",";
    expect(json, "read_count", 2);
    expect(json, "read_uring", 1);
    expect(json, "read_worst_uring", 0);
    expect(json, "write_uring", 0);
    expect(json, "write_worst_uring", 0);
    expect(json, "sync_count", 2);
    expect(json, "sync_uring", 1);
    expect(json, "sync_worst_uring", 1);
}

void paired_maxima()
{
    request_stats stats;
    constexpr std::uint64_t second = 1'000'000'000;
    // Longest wait, longest hold and longest callback are distinct.
    stats.record(request_op::read, {10, 12, 10 + 6 * second, 10 + 6 * second, 11 + 6 * second});
    stats.record(request_op::read, {20, 20, 21, 21, 21 + 5 * second});
    stats.record(request_op::read, {30, 40, 30 + 4 * second, 30 + 4 * second, 30 + 7 * second, EIO, -ENOENT});
    stats.record(request_op::write, {40, 40, 42, 49, 49 + second});
    stats.record(request_op::other, {50, 50, 51, 51, 52});
    const auto result = summary(stats);
    expect(result, "read_count", 3);
    expect(result, "read_wait_ns", 10 * second + 1);
    expect(result, "read_hold_ns", 8 * second + 1);
    expect(result, "read_wait_max_ns", 6 * second);
    expect(result, "read_hold_max_ns", 5 * second);
    expect(result, "read_total_max_ns", 7 * second);
    expect(result, "read_worst_entered_ns", 30);
    expect(result, "read_worst_wait_ns", 4 * second);
    expect(result, "read_worst_queue_ns", 10);
    expect(result, "read_worst_lock_ns", 4 * second - 10);
    expect(result, "read_worst_hold_ns", 3 * second);
    expect(result, "read_worst_errno", EIO);
    expect(result, "read_worst_reply", -ENOENT);
    expect(result, "read_errors", 1);
    expect(result, "read_reply_errors", 1);
    expect(result, "read_wait_1s", 2);
    expect(result, "read_hold_1s", 2);
    expect(result, "read_total_1s", 3);
    expect(result, "write_count", 1);
    expect(result, "write_hold_1s", 1);
    expect(result, "write_queue_ns", 0);
    expect(result, "write_enroll_ns", 7);
    expect(result, "sync_count", 0);
    expect(result, "sync_total_max_ns", 0);
}

void failed_admission()
{
    request_stats stats;
    stats.record(request_op::read, {100, 0, 0, 0, 110, EINTR});
    stats.record(request_op::read, {120, 121, 0, 0, 132, EIO});
    stats.record(request_op::write, {140, 140, 141, 0, 160, EBUSY});
    stats.record(request_op::sync, {200, 200, 210, 210, 212, 0, -ENOENT});
    const auto result = summary(stats);
    expect(result, "read_queue_ns", 11);
    expect(result, "read_lock_ns", 11);
    expect(result, "read_wait_ns", 22);
    expect(result, "read_hold_ns", 0);
    expect(result, "read_errors", 2);
    expect(result, "read_interrupted", 1);
    expect(result, "write_enroll_ns", 19);
    expect(result, "write_hold_ns", 0);
    expect(result, "sync_errors", 0);
    expect(result, "sync_reply_errors", 1);
}

void two_read_admissions()
{
    request_stats stats;
    constexpr std::uint64_t second = 1'000'000'000;
    // Two admissions, then one canceled on the second queue and one
    // aborted while the guard is released for I/O.
    stats.record(request_op::read, {10, 12, 15, second + 42, second + 53, 0, 0, 20, second + 20, second + 27});
    stats.record(request_op::read, {60, 62, 64, 0, 90, EINTR, 0, 70, 80});
    stats.record(request_op::read, {100, 100, 101, 0, 130, EIO, 0, 104});
    const auto result = summary(stats);
    expect(result, "read_count", 3);
    expect(result, "read_hints", 3);
    expect(result, "read_queue_ns", 21);
    expect(result, "read_lock_ns", 21);
    expect(result, "read_wait_ns", 42);
    expect(result, "read_enroll_ns", 0);
    expect(result, "read_hold_ns", 25);
    expect(result, "read_hint_ns", second + 36);
    expect(result, "read_hint_max_ns", second);
    expect(result, "read_hint_1s", 1);
    expect(result, "read_total_1s", 1);
    expect(result, "read_wait_1s", 0);
    expect(result, "read_hold_1s", 0);
    expect(result, "read_total_max_ns", second + 43);
    expect(result, "read_worst_wait_ns", 27);
    expect(result, "read_worst_hint_ns", second);
    expect(result, "read_worst_hold_ns", 16);
    expect(result, "read_interrupted", 1);
    check(result.find("request_write_hint") == std::string::npos, "unexpected hints without parallel reads");

    request_stats demand;
    demand.record(request_op::read, {10, 12, 15, 15, 80, 0, 0, 0, 0, 0, 40, 4, 6});
    const auto report = summary(demand);
    expect(report, "read_queue_ns", 6);
    expect(report, "read_lock_ns", 9);
    expect(report, "read_fetch_ns", 40);
    expect(report, "read_hold_ns", 15);
    check(report.find("request_read_hint") == std::string::npos, "demand counted as a point hint");
}

void unwind()
{
    request_stats stats;
    cli::fair_requests queue;

    struct owner
    {
        std::mutex mutex;

        std::unique_lock<std::mutex> acquire()
        {
            return std::unique_lock(mutex);
        }
    } guard;

    {
        const auto start = cli::monotonic_ns();
        request_timer timer{&stats, request_op::sync, {start}};
        try
        {
            auto hold = queue.acquire(guard, [] { return false; }, [&] { timer.sample.head = cli::monotonic_ns(); });
            const request_timer::scope timing{timer};
            timer.sample.locked = timer.sample.ready = cli::monotonic_ns();
            throw std::runtime_error("simulated sync failure");
        }
        catch (const std::runtime_error&)
        {
            const auto stopped = timer.sample.end;
            timer.stop();
            check(stopped && stopped == timer.sample.end, "error reply moved service boundary past unlock");
            timer.sample.code = EIO;
        }
    }
    const auto result = summary(stats);
    expect(result, "sync_count", 1);
    expect(result, "sync_errors", 1);
    expect(result, "sync_worst_errno", EIO);
    bool head = false;
    auto hold = queue.acquire(guard, [] { return true; }, [&] { head = true; });
    check(!head && !hold.owns_lock(), "canceled request entered lock wait");
}

void observed_intervals()
{
    request_stats stats;
    check(!stats.snapshot(true, 0), "started an interval without observation");
    stats.enable_observation();
    stats.record(request_op::write, {1, 2, 4, 7, 11});
    const auto lifetime = stats.snapshot(false, 0).value();
    check(lifetime.starts_with(R"({"window":0,"started_ns":0,)"), "expected lifetime counts");
    expect(lifetime, "write_count", 1);
    const auto first = stats.snapshot(true, 4).value();
    check(first.starts_with(R"({"window":1,)"), "missing window number");
    expect(first, "write_count", 0);
    {
        const auto start = cli::monotonic_ns();
        request_timer timer{&stats, request_op::read, {start, start, start, start, start + 47}};
        timer.sample.uring = true;
        check(!stats.snapshot(true, 4), "lost active callback across window change");
        const auto busy = stats.snapshot(false, 4).value();
        check(busy.find(R"("in_flight":1,)") != std::string::npos, "missing in-flight callback");
        expect(busy, "read_count", 0);
    }
    const auto observed = stats.snapshot(false, 4).value();
    check(
        observed.find(R"("in_flight":0,"crossed":0,"fuse_uring_depth":4,)") != std::string::npos,
        "bad interval state"
    );
    expect(observed, "read_count", 1);
    expect(observed, "read_uring", 1);
    expect(observed, "read_worst_hold_ns", 47);
    expect(stats.snapshot(false, 4).value(), "read_count", 1);
    const auto second = stats.snapshot(true, 4).value();
    check(second.starts_with(R"({"window":2,)"), "reset skipped an interval");
    expect(second, "read_count", 0);
    // Simulate a callback preempted between its timestamp and timer registration.
    stats.record(request_op::read, {1, 2, 4, 7, 11});
    check(stats.snapshot(false, 4)->find(R"("crossed":1,)") != std::string::npos, "unreported interval overlap");
    const auto all = summary(stats);
    expect(all, "read_count", 2);
    expect(all, "write_count", 1);
    expect(all, "read_total_max_ns", 47);
}

void path_counters()
{
    using timing = io::path_timing;
    request_stats stats(true);
    stats.enable_observation();
    const auto first = stats.turns();
    check(stats.acquired_since(first) == 0, "unexpected first turn");
    check(stats.acquired_since(first) == 1, "missed a concurrent turn");
    cli::request_sample slow{10, 11, 91, 91, 121};
    slow.intervening = 7;
    slow.path.ns[static_cast<unsigned>(timing::phase::close)] = 20;
    cli::request_sample fast{10, 11, 12, 12, 42};
    fast.intervening = 1;
    fast.path.ns[static_cast<unsigned>(timing::phase::submit)] = 25;
    stats.record(request_op::write, slow);
    stats.record(request_op::write, fast);
    stats.record(request_op::create, {10, 11, 15, 20, 34});
    stats.record(request_op::create, {10, 0, 0, 0, 12, EINTR});
    stats.record(request_op::release, fast);
    const auto json = summary(stats);
    expect(json, "create_count", 2);
    expect(json, "create_wait_ns", 12);
    expect(json, "create_hold_ns", 14);
    expect(json, "release_count", 1);
    check(stats.snapshot(false, 0)->find("request_create") == std::string::npos, "metadata leaked into admin");
    check(summary(request_stats{}).find("request_create") == std::string::npos, "metadata without path stats");
    expect(json, "write_path_close_ns", 20);
    expect(json, "write_worst_path_close_ns", 20);
    expect(json, "write_path_submit_ns", 25);
    expect(json, "write_worst_path_submit_ns", 0);
    expect(json, "write_intervening", 8);
    expect(json, "write_worst_intervening", 7);
    expect(*stats.snapshot(true, 0), "write_intervening", 0);
    expect(*stats.snapshot(false, 0), "write_path_close_ns", 0);
    check(summary(request_stats{}).find("path_") == std::string::npos, "unexpected default profiling");

    timing sample;
    const auto start = cli::monotonic_ns();
    {
        const timing::capture active(sample);
        const timing::scope transaction(timing::phase::publish);
        try
        {
            const timing::scope sub(timing::phase::close);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            throw std::runtime_error("leave nested phase");
        }
        catch (const std::runtime_error& e)
        {
            check(std::string_view(e.what()) == "leave nested phase", "unexpected phase exception");
        }
        std::jthread other([] { const timing::scope foreign(timing::phase::read); });
    }
    const auto elapsed = cli::monotonic_ns() - start;
    const auto nested = sample.ns[static_cast<unsigned>(timing::phase::close)];
    const auto outer = sample.ns[static_cast<unsigned>(timing::phase::publish)];
    check(nested && outer && nested + outer <= elapsed, "double counted nested interval");
    check(!sample.ns[static_cast<unsigned>(timing::phase::read)], "captured another thread");
}

void concurrent_recording()
{
    request_stats stats;
    stats.enable_observation();
    check(stats.snapshot(true, 0).has_value(), "initial timing interval");
    {
        std::vector<std::jthread> workers;
        workers.reserve(4);
        for (unsigned i = 0; i < 4; ++i)
        {
            workers.emplace_back(
                [&]
                {
                    for (int n = 0; n < 1000; ++n)
                    {
                        request_timer timer{&stats, request_op::write, {1, 2, 4, 7, 11}};
                    }
                }
            );
        }
        for (int n = 0; n < 64; ++n)
        {
            expect(stats.snapshot(false, 0).value(), "read_count", 0);
        }
    }
    expect(stats.snapshot(false, 0).value(), "write_count", 4000);
    const auto result = summary(stats);
    expect(result, "write_count", 4000);
    expect(result, "write_wait_ns", 24000);
    expect(result, "write_hold_ns", 16000);
    expect(result, "write_total_max_ns", 10);
}
} // namespace

void shorafs_request_stats_tests()
{
    using namespace std::chrono_literals;
    cli::receive_gap gaps;
    gaps.observe(10us);
    gaps.observe(10us);
    check(gaps.budget() == 0ns, "isolated requests armed polling");
    gaps.observe(10us);
    check(gaps.budget() == 22us, "missing short receive window");
    for (int i = 0; i < 100; ++i)
    {
        gaps.observe(45us);
    }
    check(gaps.budget() == 50us, "unbounded receive polling");
    gaps.observe(51us);
    check(gaps.budget() == 0ns, "slow stream kept polling");
    transport_counts();
    paired_maxima();
    two_read_admissions();
    failed_admission();
    unwind();
    observed_intervals();
    path_counters();
    concurrent_recording();
}
} // namespace tau::shora::test
