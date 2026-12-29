#include "logged_mount.hpp"

#include <tau/shora/device/file_device.hpp>
#include "request_stats.hpp"

namespace tau::shora::cli
{
namespace
{
write_log::devices open_logs(const std::vector<std::string>& paths, bool writable)
{
    require(!paths.empty() && paths.size() <= 2, errc::invalid, "expected one or two --write-log files");
    write_log::devices logs{};
    for (std::size_t i = 0; i < paths.size(); ++i)
    {
        logs[i] = file_device::open(paths[i], writable);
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
    bool automatic
)
    : session_(
          members,
          volume,
          open_logs(legs, writable),
          writable ? logged_session::mode::writable : logged_session::mode::read_only,
          {},
          shora_fs::unix_ns,
          writable ? 4_KiB : 0
      )
    , writable_(writable)
    , max_write_(session_.max_write())
    , cache_(cache_bytes, automatic)
{
}

void logged_mount::open_directory(std::uint64_t ino, std::uint64_t handle)
{
    const auto self = require_value(stat(ino), errc::invalid, "missing directory");
    listing entries{{ino, true, "."}, {self.parent, true, ".."}};
    for (auto& f : session_.list(ino))
    {
        entries.push_back({f.ino, f.directory, std::move(f.name)});
    }
    directories_.emplace(std::pair{ino, handle}, std::move(entries));
}

void logged_mount::read_directory(std::uint64_t ino, std::uint64_t handle, std::uint64_t offset, listing& out) const
{
    const auto& entries = directories_.at({ino, handle});
    auto page = std::span(entries).subspan(std::min(offset, entries.size()));
    page = page.first(std::min<std::size_t>(page.size(), 64));
    out.assign(page.begin(), page.end());
}

void logged_mount::close_directory(std::uint64_t ino, std::uint64_t handle)
{
    directories_.erase({ino, handle});
}

logged_mount::file logged_mount::create(
    const std::string& name,
    std::uint64_t parent,
    std::optional<shora_fs::attributes> attrs
)
{
    return mutate([&] { return session_.create(name, parent, attrs); });
}

logged_mount::file logged_mount::mkdir(
    const std::string& name,
    std::uint64_t parent,
    std::optional<shora_fs::attributes> attrs
)
{
    return mutate([&] { return session_.mkdir(name, parent, attrs); });
}

void logged_mount::rmdir(const std::string& name, std::uint64_t parent)
{
    mutate([&] { session_.rmdir(name, parent); });
}

void logged_mount::unlink(const std::string& name, std::uint64_t parent, bool keep)
{
    const auto old = lookup(name, parent);
    mutate([&] { session_.unlink(name, parent, keep); });
    if (old && !keep)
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
    const auto old = lookup(to, dest);
    mutate([&] { session_.rename(from, to, parent, dest, keep); });
    if (old && !keep && (from != to || parent != dest))
    {
        cache_.retire(old->ino);
    }
}

void logged_mount::exchange(std::uint64_t first, std::uint64_t second)
{
    mutate([&] { session_.exchange(first, second); });
}

void logged_mount::reclaim(std::uint64_t ino)
{
    mutate([&] { session_.reclaim(ino); });
    cache_.retire(ino);
}

void logged_mount::touch_access(std::uint64_t ino)
{
    try
    {
        mutate([&] { session_.touch_access(ino); });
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
    mutate([&] { session_.set_attributes(ino, change); });
    if (change.size)
    {
        cache_.invalidate(ino);
    }
}

void logged_mount::truncate(std::uint64_t ino, std::uint64_t size)
{
    mutate([&] { session_.truncate(ino, size); });
    cache_.invalidate(ino);
}

file_cache::file logged_mount::snapshot(std::uint64_t ino)
{
    const auto f = require_value(stat(ino), errc::invalid, "missing inode");
    require(!f.directory, errc::invalid, "not a regular file");
    // RAM only. Every content change invalidates this inode before
    // the next reader, and physical write-back never changes the view.
    return {
        ino,
        1,
        f.size,
        [this, ino](auto offset, auto length) { return session_.read(ino, offset, length); },
        {},
        true
    };
}

byte_buffer logged_mount::read(std::uint64_t ino, std::uint64_t offset, std::size_t length)
{
    auto source = snapshot(ino);
    if (offset >= source.size || !length)
    {
        return {};
    }
    return cache_.read(source, offset, std::min(length, source.size - offset));
}

void logged_mount::write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    mutate([&] { session_.write(ino, offset, bytes); });
    cache_.invalidate(ino);
}

void logged_mount::punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length)
{
    mutate([&] { session_.punch_hole(ino, offset, length); });
    cache_.invalidate(ino);
}

void logged_mount::zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size)
{
    if (length > max_write_ && length <= 8_MiB)
    {
        account(session_.drain());
    }
    mutate([&] { session_.zero_range(ino, offset, length, keep_size); });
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
    const auto count = mutate([&] { return session_.copy_range(source, from, dest, to, length); });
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

bool logged_mount::step(bool force)
{
    const auto result = session_.drain_step(logged_session::batch_pages, force);
    account(result);
    return result.edits || result.remap;
}

void logged_mount::collect_batch()
{
    account(session_.drain());
    session_.collect();
}

void logged_mount::sync(bool covered)
{
    const auto start = monotonic_ns();
    if (!covered)
    {
        session_.sync();
    }
    counters_.barrier_ns += monotonic_ns() - start;
    ++counters_.syncs;
}

void logged_mount::finish(bool drain)
{
    require_live();
    if (writable_)
    {
        sync();
        if (drain)
        {
            account(session_.drain());
        }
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
        background_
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
    }
}

void logged_mount::report(std::ostream& out) const
{
    out << R"(,"syncs":)" << counters_.syncs << R"(,"barrier_ns":)" << counters_.barrier_ns;
    report_log(out, log_stats());
}

log_maintenance::log_maintenance(logged_mount& fs)
    : fs_(fs)
{
    if (fs.writable())
    {
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }
}

std::unique_lock<std::mutex> log_maintenance::acquire(bool barrier)
{
    std::unique_lock lock(mutex_);
    if (!barrier && serving_)
    {
        ++waiting_;
        wake_.wait(lock, [&] { return !serving_; });
        --waiting_;
    }
    if (failure_)
    {
        std::rethrow_exception(failure_);
    }
    // Wake immediately between requests on a burst. A barrier may
    // bypass a running step and must not inspect its private session.
    if (!serving_ && fs_.writable() && !pressure_)
    {
        const auto s = fs_.session_.stats();
        if (s.visible != s.applied && s.occupied_bytes >= s.ring_bytes / 10 * 7)
        {
            pressure_ = true;
            wake_.notify_one();
        }
    }
    return lock;
}

void log_maintenance::run(std::stop_token stop)
{
    std::unique_lock lock(mutex_);
    bool more = false;
    while (!stop.stop_requested())
    {
        wake_.wait_for(lock, stop, std::chrono::milliseconds(more ? 1 : 10), [&] { return pressure_; });
        pressure_ = false;
        if (stop.stop_requested() || waiting_)
        {
            continue;
        }
        try
        {
            fs_.session_.sync();
            serving_ = true;
            lock.unlock();
            const auto before = fs_.batches_;
            more = fs_.step(false);
            fs_.background_ += fs_.batches_ - before;
            lock.lock();
            serving_ = false;
            wake_.notify_all();
        }
        catch (...)
        {
            if (!lock.owns_lock())
            {
                lock.lock();
            }
            failure_ = std::current_exception();
            serving_ = false;
            wake_.notify_all();
            return;
        }
    }
}
} // namespace tau::shora::cli
