#include "logged_mount.hpp"

#include <tau/shora/device/file_device.hpp>
#include "../common/scrub_json.hpp"
#include "request_stats.hpp"

#include <cstdlib>
#include <ctime>
#include <iostream>
#include <ranges>

namespace tau::shora::cli
{
namespace
{
const bool trace_log = std::getenv("SHORA_LOG_TRACE") != nullptr;

std::uint64_t worker_cpu_ns()
{
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1'000'000'000ULL + t.tv_nsec;
}

logged_index_cache worker_cache(logged_index_cache cache)
{
#if defined(TAU_SHORA_DISPATCH)
    // Exercise pressure on small file-backed fixtures.
    if (std::getenv("SHORAFS_TEST_FOLD"))
    {
        cache.suffix_pairs = paged_index::max_deferred_changes / 32 * 17;
        cache.files = 16;
    }
#endif
    return cache;
}

write_log::devices open_logs(const std::vector<std::string>& paths, bool writable, bool direct)
{
    require(!paths.empty() && paths.size() <= 2, errc::invalid, "expected one or two --write-log files");
    write_log::devices logs{};
    for (std::size_t i = 0; i < paths.size(); ++i)
    {
        logs[i] = file_device::open_log(paths[i], writable, direct);
    }
    return logs;
}
} // namespace

logged_mount::logged_mount(
    const zoned_file_set& members,
    const std::string& volume,
    const std::vector<std::string>& legs,
    bool writable,
    std::size_t cache_bytes,
    bool automatic,
    logged_index_cache cache,
    bool direct
)
    : logged_mount(members, volume, open_logs(legs, writable, direct), writable, cache_bytes, automatic, cache)
{
}

logged_mount::logged_mount(
    const zoned_file_set& members,
    const std::string& volume,
    const write_log::devices& logs,
    bool writable,
    std::size_t cache_bytes,
    bool automatic,
    logged_index_cache cache
)
    : session_(
          members,
          volume,
          logs,
          writable ? logged_session::mode::writable : logged_session::mode::read_only,
          {},
          shora_fs::unix_ns,
          writable ? 4_KiB : 0,
          worker_cache(cache)
      )
    , writable_(writable)
    , max_write_(session_.max_write())
    , cache_(cache_bytes, automatic)
{
    if (writable)
    {
#if defined(TAU_SHORA_DISPATCH)
        if (std::getenv("SHORAFS_TEST_LOW_MEMORY"))
        {
            session_.configure_scans({.bytes = 64_MiB});
        }
        if (std::getenv("SHORAFS_TEST_SHORT_PLAN"))
        {
            session_.configure_scans({.addresses = 1});
        }
#endif
        session_.enable_pipeline(mutex_, io::backend::threads, yield_receiver);
        if (automatic)
        {
            session_.cache_installed(cache_bytes);
        }
    }
}

void logged_mount::open_directory(std::uint64_t ino, std::uint64_t handle)
{
    session_.open_directory(ino, handle);
}

void logged_mount::read_directory(std::uint64_t ino, std::uint64_t handle, std::uint64_t offset, listing& out) const
{
    session_.read_directory(ino, handle, offset, out);
}

void logged_mount::close_directory(std::uint64_t ino, std::uint64_t handle)
{
    session_.close_directory(ino, handle);
}

logged_mount::file logged_mount::create(
    const std::string& name,
    std::uint64_t parent,
    std::optional<shora_fs::attributes> attrs
)
{
    return session_.create(name, parent, attrs);
}

logged_mount::file logged_mount::mkdir(
    const std::string& name,
    std::uint64_t parent,
    std::optional<shora_fs::attributes> attrs
)
{
    return session_.mkdir(name, parent, attrs);
}

void logged_mount::rmdir(const std::string& name, std::uint64_t parent)
{
    session_.rmdir(name, parent);
}

void logged_mount::unlink(const std::string& name, std::uint64_t parent, bool keep)
{
    const auto old = keep ? std::nullopt : lookup(name, parent);
    session_.unlink(name, parent, keep);
    if (old)
    {
        cache_.retire(old->ino);
    }
}

void logged_mount::rename(
    const std::string& from,
    const std::string& to,
    std::uint64_t parent,
    std::uint64_t dest,
    bool keep
)
{
    const auto old = keep ? std::nullopt : lookup(to, dest);
    session_.rename(from, to, parent, dest, keep);
    if (old && (from != to || parent != dest))
    {
        cache_.retire(old->ino);
    }
}

void logged_mount::exchange(std::uint64_t first, std::uint64_t second)
{
    session_.exchange(first, second);
}

void logged_mount::reclaim(std::uint64_t ino)
{
    session_.reclaim(ino);
    cache_.retire(ino);
}

void logged_mount::touch_access(std::uint64_t ino)
{
    try
    {
        session_.touch_access(ino);
    }
    catch (const error& e)
    {
        // A full filesystem must still permit reads and range copies.
        if (e.code != errc::no_space)
        {
            throw;
        }
        require_live();
    }
}

void logged_mount::set_attributes(std::uint64_t ino, const shora_fs::attribute_change& change)
{
    session_.set_attributes(ino, change);
    if (change.size)
    {
        cache_.invalidate(ino);
    }
}

void logged_mount::truncate(std::uint64_t ino, std::uint64_t size)
{
    session_.truncate(ino, size);
    cache_.invalidate(ino);
}

file_cache::file logged_mount::snapshot(std::uint64_t ino, logged_session::demand* work)
{
    const auto f = require_value(stat(ino), errc::invalid, "missing inode");
    require(!f.directory, errc::invalid, "not a regular file");
    // RAM only. Every content change invalidates this inode before
    // the next reader, and physical write-back never changes the view.
    return {
        ino,
        1,
        f.size,
        [this, ino, work](auto offset, auto length) { return session_.read(ino, offset, length, work); },
        {},
        true
    };
}

byte_buffer logged_mount::read(
    std::uint64_t ino,
    std::uint64_t offset,
    std::size_t length,
    logged_session::demand* work
)
{
    auto source = snapshot(ino, work);
    if (offset >= source.size || !length)
    {
        return {};
    }
    return cache_.read(source, offset, std::min(length, source.size - offset));
}

void logged_mount::write(
    std::uint64_t ino,
    std::uint64_t offset,
    std::span<const std::uint8_t> bytes,
    bool buffered,
    const write_log::prepared_page* prepared,
    logged_session::demand* work
)
{
    cache_.invalidate(ino);
#if defined(TAU_SHORA_DISPATCH)
    if (bytes.size() > 65536)
    {
        park_at_unlock(mutex_, "SHORAFS_TEST_SUBMIT");
    }
#endif
    session_.write(ino, offset, bytes, buffered, prepared, work);
}

void logged_mount::punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length)
{
    session_.punch_hole(ino, offset, length);
    cache_.invalidate(ino);
}

void logged_mount::zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size)
{
    if (length > std::min(max_write_, logged_session::inline_limit) && length <= 8_MiB)
    {
        if (serving_)
        {
            throw logged_session::retry("native zero range during write-back");
        }
        account(session_.drain());
    }
    session_.zero_range(ino, offset, length, keep_size);
    cache_.invalidate(ino);
}

std::size_t logged_mount::copy_range(
    std::uint64_t source,
    std::uint64_t from,
    std::uint64_t dest,
    std::uint64_t to,
    std::size_t length
)
{
    const auto count = session_.copy_range(source, from, dest, to, length);
    if (count)
    {
        cache_.invalidate(dest);
    }
    return count;
}

void logged_mount::cache_file(
    std::uint64_t ino,
    shora_fs::selection action,
    std::uint64_t offset,
    std::optional<std::uint64_t> length
)
{
    auto source = snapshot(ino);
    using op = shora_fs::selection;
    switch (action)
    {
        case op::prefetch:
            cache_.prefetch(source, offset, length);
            break;
        case op::pin:
            cache_.pin(source, offset, length);
            break;
        case op::unpin:
            cache_.unpin(source, offset, length);
            break;
        case op::drop:
            session_.drop_installed(ino);
            cache_.invalidate(ino);
            break;
    }
}

void logged_mount::account(const logged_session::drain_result& result)
{
    batches_ += result.edits;
    pages_ += result.pages;
    copies_ += result.carried;
}

void logged_mount::record_turn(
    logged_session::drain_result& result,
    std::uint64_t start,
    std::uint64_t cpu,
    const char* reason
)
{
    const auto end = monotonic_ns();
    result.timing.end(end);
    if (last_turn_)
    {
        profile_.gap.add(start - last_turn_);
    }
    last_turn_ = end;
    profile_.add(result.timing, end - start, worker_cpu_ns() - cpu, result.pages);
    account(result);
    if (trace_log)
    {
        const auto space = session_.stats();
        std::cerr << "log turn reason=" << reason << " pages=" << result.pages << " copies=" << result.carried
                  << " retries=" << result.refusals << " dirty=" << space.dirty_bytes / 4_KiB
                  << " hot=" << space.retained_bytes / 4_KiB << " pending=" << space.visible - space.applied
                  << " append=" << space.free_pages << " frames=" << space.free_frames << " slots=" << space.free_slots
                  << " ns=" << end - start << '\n';
    }
}

void logged_mount::collect_batch()
{
    if (serving_)
    {
        throw logged_session::retry("collection during write-back");
    }
    account(session_.drain());
    session_.collect();
}

void logged_mount::sync()
{
    const auto start = monotonic_ns();
    group_.sync(session_, mutex_);
    const auto elapsed = monotonic_ns() - start;
    counters_.barrier_ns += elapsed;
    thread_barrier_ns += elapsed;
    ++counters_.syncs;
}

void logged_mount::finish(bool drain)
{
    if (stopped_)
    {
        require(!drain, errc::invalid, "interrupted log installation cannot drain");
        return;
    }
    require_live();
    if (writable_)
    {
        sync();
        if (drain)
        {
            // The worker has joined. Use its exact grouped trial and
            // verified floor release, without pacing or heat deferral.
            std::unique_lock lock(mutex_);
            auto report = monotonic_ns();
            for (;;)
            {
                const auto s = session_.stats();
                if (s.applied == s.visible && !session_.remap_pending())
                {
                    break;
                }
                const auto cpu = worker_cpu_ns();
                const auto start = monotonic_ns();
                auto step = session_.background_step(lock, session_.background_budget(), true, {}, {}, start);
                require(step.edits || step.remap || step.fold, errc::io, "log drain made no progress");
                record_turn(step, start, cpu, "unmount");
                if (last_turn_ - report >= 5'000'000'000)
                {
                    report = last_turn_;
                    const auto left = session_.stats();
                    std::cerr << "shorafs: draining log, " << left.dirty_bytes / 4_KiB << " dirty pages, "
                              << left.visible - left.applied << " records left\n";
                }
            }
        }
        session_.close();
    }
}

fs_log_stats logged_mount::log_stats() const
{
    const auto s = session_.stats();
    return {
        s.dirty_bytes,
        s.retained_bytes,
        s.pinned_bytes,
        s.occupied_bytes,
        s.ring_bytes,
        batches_,
        pages_,
        copies_,
        retries_,
        background_,
        profile_,
        session_.credit_stats()
    };
}

void report_log(std::ostream& out, const fs_log_stats& s)
{
    if (s.capacity)
    {
        out << R"(,"log_dirty_bytes":)" << s.dirty << R"(,"log_retained_bytes":)" << s.retained
            << R"(,"log_pinned_bytes":)" << s.pinned << R"(,"log_occupied_bytes":)" << s.occupied
            << R"(,"log_capacity_bytes":)" << s.capacity << R"(,"log_batches":)" << s.batches << R"(,"log_pages":)"
            << s.pages << R"(,"log_copies":)" << s.copies << R"(,"log_retries":)" << s.retries
            << R"(,"log_background_batches":)" << s.background;
        const auto& p = s.profile;
        out << R"(,"log_turns":)" << p.turns.count << R"(,"log_turn_ns":)" << p.turns.ns << R"(,"log_worker_cpu_ns":)"
            << p.cpu_ns << R"(,"log_gaps":)" << p.gap.count << R"(,"log_gap_ns":)" << p.gap.ns
            << R"(,"log_pacing_waits":)" << p.pacing.count << R"(,"log_pacing_ns":)" << p.pacing.ns
            << R"(,"log_refused_waits":)" << p.refused.count << R"(,"log_refused_ns":)" << p.refused.ns;
        const auto credit = [&](const char* name, log_credit c)
        {
            out << R"(,"log_min_free_)" << name << R"(":)" << c.minimum << R"(,"log_peak_)" << name << R"(_percent":)"
                << c.peak_percent;
        };
        credit("ring_bytes", s.credits.ring_bytes);
        credit("frames", s.credits.frames);
        credit("append_pages", s.credits.append_pages);
        credit("slots", s.credits.slots);
        out << R"(,"log_turn_sizes":{)";
        for (std::size_t i = 0; i < log_profile::limits.size(); ++i)
        {
            out << (i ? "," : "") << '"' << log_profile::limits[i] << R"(":)" << p.sizes[i];
        }
        out << R"(,"larger":)" << p.sizes.back() << R"(},"log_stages":{)";
        static constexpr std::array names{"select",      "commit_before", "freeze",        "replay",       "pack",
                                          "tree",        "seal",          "append",        "index_build",  "invalidate",
                                          "index_write", "flush",         "index_compare", "certificate",  "paths",
                                          "pack_check",  "refresh",       "retire",        "commit_after", "floor",
                                          "cleanup",     "maintenance",   "fold"};
        static_assert(names.size() == log_stages{}.size());
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            out << (i ? "," : "") << '"' << names[i] << R"(":{"count":)" << p.stages[i].count << R"(,"ns":)"
                << p.stages[i].ns << '}';
        }
        out << '}';
    }
}

fs_image_stats logged_mount::image_stats() const
{
    const auto s = session_.stats();
    return {s.installed_hits, s.installed_log_hits, s.installed_misses, s.installed_rejected};
}

void report_images(std::ostream& out, const fs_image_stats& stats)
{
    out << R"(,"log_installed_hits":)" << stats.ram << R"(,"log_installed_log_hits":)" << stats.log
        << R"(,"log_installed_misses":)" << stats.misses << R"(,"log_installed_rejected":)" << stats.rejected;
}

void logged_mount::report(std::ostream& out) const
{
    out << R"(,"syncs":)" << counters_.syncs << R"(,"barrier_ns":)" << counters_.barrier_ns;
    report_log(out, log_stats());
    report_images(out, image_stats());
#if defined(TAU_SHORA_DISPATCH)
    const auto work = session_.stats();
    out << R"(,"log_selection_scans":)" << work.selection_scans << R"(,"log_selection_records":)"
        << work.selection_records;
#endif
    out << R"(,"read_repair":)" << read_repair_json(session_.read_stats(), session_.stats().members);
}

log_maintenance::log_maintenance(logged_mount& fs)
    : fs_(fs)
{
    if (fs.writable())
    {
        recovering_ = fs.session_.stats().dirty_bytes != 0;
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }
}

// Leave the guard to the worker and to any still-funded callbacks.
// Hand the result of each turn back to all refused callers before
// allowing another turn or letting new requests spend the credits.
bool log_maintenance::advance(std::unique_lock<std::mutex>& guard, bool& collected)
{
    // During a native flush or trial the pack has no final span yet.
    // Retry as soon as it can accept queued references.
    if (fs_.session_.wait_for_flush())
    {
        ++fs_.retries_;
        return true;
    }
    const auto s = fs_.session_.stats();
    if (!fs_.serving_ && s.visible == s.applied && !fs_.session_.remap_pending())
    {
        if (collected || !fs_.session_.collect())
        {
            return false;
        }
        collected = true;
        ++fs_.retries_;
    }
    else
    {
        const auto before = turns_;
        ++waiting_;
        ++fs_.retries_;
        fs_.wake_.notify_all();
        yield_receiver();
        fs_.wake_.wait(guard, [&] { return turns_ != before; });
        resumed();
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
    }
    return true;
}

void log_maintenance::resumed()
{
    if (!--resuming_)
    {
        fs_.wake_.notify_all();
    }
}

bool log_maintenance::retry_append(std::unique_lock<std::mutex>& guard, std::uint64_t arrival, bool& collected)
{
    const auto self = refused_.try_emplace(arrival).first;
    const auto leave = [&]
    {
        const bool pending = self->second.resumed;
        refused_.erase(self);
        // The next append can enter once this one yields the guard,
        // before its I/O completes. A new refusal keeps the arrival.
        fs_.wake_.notify_all();
        if (pending)
        {
            resumed();
        }
    };
    bool progress = true;
    try
    {
        if (self == refused_.begin())
        {
            // No one behind the oldest can enter before another turn.
            for (auto& item : refused_ | std::views::values)
            {
                if (std::exchange(item.resumed, false))
                {
                    resumed();
                }
            }
            self->second.waiting = true;
            progress = advance(guard, collected);
            self->second.waiting = false;
        }
        else
        {
            ++fs_.retries_;
        }
        if (self != refused_.begin() && !failure_)
        {
            yield_receiver();
            fs_.wake_.wait(guard, [&] { return failure_ || self == refused_.begin(); });
        }
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
        // As on first admission, only the head may wait for a submission
        // to finish. Dropping our place before this wait lets all the
        // followers race for the same newly returned credits.
        fs_.session_.stats();
    }
    catch (...)
    {
        leave();
        throw;
    }
    leave();
    return progress;
}

void log_maintenance::record_wait(log_interval& total, const char* reason, std::uint64_t ns)
{
    total.add(ns);
    if (trace_log)
    {
        std::cerr << "log wait reason=" << reason << " ns=" << ns << '\n';
    }
}

std::unique_lock<std::mutex> log_maintenance::acquire(bool barrier, bool write, bool observe)
{
    trace_wait("guard");
    std::unique_lock<std::mutex> lock;
    if (write && combining && combining->guard)
    {
        lock = std::move(combining->guard);
        // A waiting writer owns an earlier admission turn. End this
        // batch rather than skipping the sync cohort.
        if (fs_.group_.queued())
        {
            lock.unlock();
        }
        else
        {
            trace_wait("combined");
            fs_.session_.stats();
        }
    }
    if (!lock)
    {
        lock = write ? fs_.group_.acquire(fs_.mutex_, fs_.session_) : fs_.group_.enter(fs_.mutex_);
    }
    if (!write && !observe)
    {
        fs_.session_.stats();
    }
    trace_wait("locked");
    if (write && fs_.writable() && !failure_)
    {
        const auto space = fs_.session_.stats();
        if (space.reserved_pages && space.free_frames)
        {
            const auto now = monotonic_ns();
            const auto delay = pacing_.reserve(now, fs_.session_.write_room());
            if (delay)
            {
                const auto turn = turns_;
                yield_receiver();
                trace_wait("pace");
#if defined(TAU_SHORA_DISPATCH)
                park_at_unlock(fs_.mutex_, "SHORAFS_TEST_PACE");
#endif
                fs_.wake_.wait_for(lock, std::chrono::nanoseconds(delay), [&] { return turns_ != turn || failure_; });
                record_wait(fs_.profile_.pacing, "pace", monotonic_ns() - now);
            }
        }
    }
    if (!barrier)
    {
        // Retirement can publish credits just before off-lock reader
        // destruction. Leave these for requests already waiting.
        const auto ready = [&]
        { return !resuming_ && (!waiting_ || !fs_.serving_ || fs_.session_.stats().applied == started_); };
        if (!ready())
        {
            yield_receiver();
            fs_.wake_.wait(lock, ready);
        }
    }
    // A submission can begin while a callback is asleep in pacing
    // or waiting for retirement. Resolve handles only after it lands.
    if (!observe)
    {
        fs_.wait_for_submission();
    }
    trace_wait("ready");
    if (failure_)
    {
        std::rethrow_exception(failure_);
    }
    return lock;
}

auto log_maintenance::next_turn() const -> clock::time_point
{
    const auto delay = fs_.session_.service_delay_ms();
    if (!delay)
    {
        return clock::time_point::min();
    }
    if (delay == UINT64_MAX)
    {
        return clock::time_point::max();
    }
    return clock::now() + std::chrono::milliseconds(delay);
}

// Check after the callback, including the last write before an idle
// interval. Reads can queue repairs. Only an earlier deadline needs a wake.
void log_maintenance::reschedule()
{
    if (!fs_.serving_ && fs_.writable() && !failure_ && deadline_ != clock::time_point::min()
        && !fs_.session_.submitting())
    {
        const auto next = next_turn();
        if (next < deadline_)
        {
            deadline_ = next;
            trace_wait("schedule");
            fs_.wake_.notify_all();
        }
    }
}

void log_maintenance::run(std::stop_token stop)
{
#if defined(TAU_SHORA_DISPATCH)
    trace_installer(fs_.mutex_);
#endif
    std::uint64_t previous_ms = 0;
    drive_load load;
    std::unique_lock lock(fs_.mutex_);
    while (!stop.stop_requested())
    {
        try
        {
            deadline_ = next_turn();
            if (resuming_)
            {
                fs_.wake_.wait(lock, stop, [&] { return !resuming_; });
                continue;
            }
            // A clean suffix has no log deadline. Allow foreground
            // work to arrive before starting an optional fold.
            const bool idle = deadline_ == clock::time_point::max() && fs_.session_.idle_fold_due();
            if (idle)
            {
                deadline_ = clock::now() + std::chrono::milliseconds(250);
            }
            const auto until = deadline_;
            if (until > clock::now())
            {
                fs_.wake_.wait_until(lock, stop, until, [&] { return waiting_ || deadline_ < until; });
            }
            if (stop.stop_requested())
            {
                return;
            }
            if (!waiting_ && fs_.group_.gathering())
            {
                fs_.wake_.wait_for(lock, stop, std::chrono::milliseconds(1), [&] { return waiting_ != 0; });
                continue;
            }
            const auto space = fs_.session_.stats();
            const auto now = monotonic_ns() / 1000000;
            const auto reads = fs_.session_.read_stats();
            load.sample(
                now,
                reads.member_read_bytes,
                reads.member_reads,
                reads.inflight_bytes,
                space.referenced_pages * 4_KiB
            );
            if (!waiting_ && !fs_.session_.needs_service())
            {
                if (!idle || !load.quiet(now) || !fs_.session_.idle_fold_due())
                {
                    continue;
                }
            }
            if (!waiting_ && fs_.session_.can_defer()
                && load.defer(
                    now,
                    space.visible,
                    (space.dirty_bytes - space.retained_bytes) / 4_KiB,
                    fs_.session_.write_room(),
                    previous_ms,
                    space.occupied_bytes >= space.ring_bytes / 2
                ))
            {
                // Recheck both the deadlines and the load, including
                // when no request follows the last one in a burst.
                fs_.wake_.wait_for(lock, stop, std::chrono::milliseconds(8), [&] { return waiting_ != 0; });
                continue;
            }
            load.started();
            started_ = space.applied;
            fs_.serving_ = true;
            trace_wait("turn");
            const auto cpu = worker_cpu_ns();
            const auto start = monotonic_ns();
            // The first credits can cost a recovery fold plus a pack.
            // A mixed turn can need a native barrier on either side
            // of placement. Leave room for both at shutdown.
            const bool short_turn = waiting_ && !space.free_frames;
            auto budget = short_turn ? logged_session::batch_pages : fs_.session_.background_budget();
            if (((!fs_.background_ && (recovering_ || fs_.session_.write_room() < 2 * budget))
                 || space.free_frames <= logged_session::batch_pages)
                && space.dirty_bytes)
            {
                budget = std::min<std::size_t>(budget, 1024);
            }
            const auto* reason = waiting_ ? "retry" : idle ? "idle" : trace_log ? fs_.session_.turn_reason() : "";
            pacing_.begin(start, budget);
            auto result = fs_.session_.background_step(
                lock,
                budget,
                waiting_ != 0,
                [this, slice = 0U]() mutable { fs_.group_.between_slices(++slice); },
                fs_.interruptible_ ? stop : std::stop_token{},
                start
            );
            if (result.stopped)
            {
                fs_.serving_ = false;
                fs_.stopped_ = true;
                return;
            }
            if (result.fold)
            {
                trace_wait("fold");
            }
            trace_wait("done");
            const auto frames = fs_.session_.stats().applied - started_;
            const auto end = monotonic_ns();
            fs_.record_turn(result, start, cpu, result.fold ? "fold" : result.remap ? "remap" : reason);
            pacing_.finish(end, result.edits ? frames : 0);
            previous_ms = (end - start) / 1000000;
            fs_.background_ += result.edits;
        }
        catch (...)
        {
            failure_ = std::current_exception();
        }
        fs_.serving_ = false;
        ++turns_;
        resuming_ = std::exchange(waiting_, 0);
        for (auto& item : refused_ | std::views::values)
        {
            if (!item.waiting && !item.resumed)
            {
                item.resumed = true;
                ++resuming_;
            }
        }
        fs_.wake_.notify_all();
        if (failure_)
        {
            return;
        }
        if (!resuming_ && fs_.session_.read_repair_pending())
        {
            // A rate-limited repair can make no progress yet.
            fs_.wake_.wait_for(lock, stop, std::chrono::milliseconds(1), [&] { return waiting_ != 0; });
        }
    }
}
} // namespace tau::shora::cli
