#include "logged_mount.hpp"

#include <tau/shora/device/file_device.hpp>
#include "../common/scrub_json.hpp"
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
    auto& current = current_[ino];
    if (!current)
    {
        listing entries{{ino, true, "."}, {self.parent, true, ".."}};
        for (auto& f : session_.list(ino))
        {
            entries.push_back({f.ino, f.directory, std::move(f.name)});
        }
        current = std::make_shared<const listing>(std::move(entries));
    }
    directories_.emplace(std::pair{ino, handle}, current);
}

void logged_mount::read_directory(std::uint64_t ino, std::uint64_t handle, std::uint64_t offset, listing& out) const
{
    const auto& entries = *directories_.at({ino, handle});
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
    current_.erase(parent);
    return session_.create(name, parent, attrs);
}

logged_mount::file logged_mount::mkdir(
    const std::string& name,
    std::uint64_t parent,
    std::optional<shora_fs::attributes> attrs
)
{
    current_.erase(parent);
    return session_.mkdir(name, parent, attrs);
}

void logged_mount::rmdir(const std::string& name, std::uint64_t parent)
{
    current_.erase(parent);
    if (const auto old = lookup(name, parent))
    {
        current_.erase(old->ino);
    }
    session_.rmdir(name, parent);
}

void logged_mount::unlink(const std::string& name, std::uint64_t parent, bool keep)
{
    current_.erase(parent);
    const auto old = lookup(name, parent);
    session_.unlink(name, parent, keep);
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
    current_.erase(parent);
    current_.erase(dest);
    if (const auto file = lookup(from, parent); file && file->directory)
    {
        current_.erase(file->ino);
    }
    const auto old = lookup(to, dest);
    if (old)
    {
        current_.erase(old->ino);
    }
    session_.rename(from, to, parent, dest, keep);
    if (old && !keep && (from != to || parent != dest))
    {
        cache_.retire(old->ino);
    }
}

void logged_mount::exchange(std::uint64_t first, std::uint64_t second)
{
    for (auto ino : {first, second})
    {
        current_.erase(ino);
        if (const auto f = stat(ino))
        {
            current_.erase(f->parent);
        }
    }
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
    session_.write(ino, offset, bytes);
    cache_.invalidate(ino);
}

void logged_mount::punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length)
{
    session_.punch_hole(ino, offset, length);
    cache_.invalidate(ino);
}

void logged_mount::zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size)
{
    if (length > max_write_ && length <= 8_MiB)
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
    require_live();
    if (writable_)
    {
        sync();
        if (drain)
        {
            account(session_.drain());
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
    out << R"(,"read_repair":)" << read_repair_json(session_.read_stats(), session_.stats().members);
}

log_maintenance::log_maintenance(logged_mount& fs)
    : fs_(fs)
{
    if (fs.writable())
    {
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }
}

// Leave the guard to the worker and to any still-funded callbacks.
// Hand the result of each turn back to all refused callers before
// allowing another turn or letting new requests spend the credits.
bool log_maintenance::advance(std::unique_lock<std::mutex>& guard, bool& collected)
{
    const auto s = fs_.session_.stats();
    if (!fs_.serving_ && s.visible == s.applied)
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
        fs_.wake_.wait(guard, [&] { return turns_ != before; });
        if (!--resuming_)
        {
            fs_.wake_.notify_all();
        }
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
    }
    return true;
}

std::unique_lock<std::mutex> log_maintenance::acquire(bool barrier, bool write)
{
    auto lock = write ? fs_.group_.acquire(fs_.mutex_) : std::unique_lock(fs_.mutex_);
    if (!barrier)
    {
        // Retirement can publish credits just before off-lock reader
        // destruction. Leave these for requests already waiting.
        fs_.wake_.wait(
            lock,
            [&] { return !resuming_ && (!waiting_ || !fs_.serving_ || fs_.session_.stats().applied == started_); }
        );
    }
    if (failure_)
    {
        std::rethrow_exception(failure_);
    }
    if (!fs_.serving_ && fs_.writable() && !pressure_ && fs_.session_.needs_service())
    {
        pressure_ = true;
        fs_.wake_.notify_all();
    }
    return lock;
}

void log_maintenance::run(std::stop_token stop)
{
    std::unique_lock lock(fs_.mutex_);
    bool more = false;
    while (!stop.stop_requested())
    {
        fs_.wake_.wait_for(
            lock,
            stop,
            std::chrono::milliseconds(more ? 1 : 10),
            [&] { return !resuming_ && (waiting_ || pressure_); }
        );
        pressure_ = false;
        if (stop.stop_requested() || resuming_ || (!waiting_ && fs_.group_.gathering()))
        {
            continue;
        }
        try
        {
            started_ = fs_.session_.stats().applied;
            fs_.serving_ = true;
            const auto result = fs_.session_.background_step(lock, logged_session::batch_pages, waiting_ != 0);
            fs_.account(result);
            fs_.background_ += result.edits;
            more = result.edits || result.remap || fs_.session_.read_repair_pending();
        }
        catch (...)
        {
            failure_ = std::current_exception();
        }
        fs_.serving_ = false;
        ++turns_;
        resuming_ = std::exchange(waiting_, 0);
        fs_.wake_.notify_all();
        if (failure_)
        {
            return;
        }
    }
}
} // namespace tau::shora::cli
