#include <tau/shora/fs/jobs.hpp>
#include "staging.hpp"

namespace tau::shora
{
namespace
{
void check_budget(const stripe_array& array, std::size_t max_bytes)
{
    const auto unit = array.stripe_bytes() / array.group_info().config.data_members();
    require(max_bytes >= unit && max_bytes <= 16_MiB, errc::bounds, "invalid job byte budget");
}

bool ready(const stripe_array& array, const std::string& index)
{
    return array.writable() && array.index_writable(index);
}
} // namespace

void shora_fs::require_live() const
{
    // Volatile windows can otherwise serve reads and accept writes without
    // touching native media after a failed foreground publication.
    require(!array_.poisoned(), errc::io, "native array needs reassembly");
}

void shora_fs::require_writable() const
{
    require_live();
    require(writable_, errc::read_only, "read-only filesystem");
    require(!job_failed_, errc::io, "native job failed, reassemble before writing");
    require(!enrolling_, errc::resource, "native replacement enrollment in progress");
}

void fs_jobs::wait_writable(std::unique_lock<std::mutex>& hold, std::chrono::milliseconds timeout) const
{
    require(hold.owns_lock(), errc::invalid, "waiting requires mount ownership");
    const bool done = !fs_.enrolling_
                      || fs_.job_change_.wait_for(
                          hold,
                          timeout,
                          [&] { return !fs_.enrolling_ || fs_.job_failed_ || fs_.stop_waiters_; }
                      );
    require(done, errc::resource, "timed out waiting for native enrollment");
    require(!fs_.stop_waiters_, errc::unavailable, "mount is stopping");
    fs_.require_writable();
}

void fs_jobs::stop_waiters()
{
    fs_.stop_waiters_ = true;
    fs_.job_change_.notify_all();
}

void fs_jobs::fail_job()
{
    fs_.job_failed_ = true;
    fs_.enrolling_ = false;
    fs_.job_change_.notify_all();
}

fs_job_status fs_jobs::status() const
{
    auto& array = fs_.array_;
    fs_job_status s;
    s.enrolling = fs_.enrolling_;
    s.failed = fs_.job_failed_ || array.poisoned();
    s.writable = fs_.writable_ && !s.enrolling && !s.failed && !fs_.stop_waiters_ && ready(array, fs_.index_);
    s.zones = array.logical_zone_count();
    if (auto r = array.rebuild_status())
    {
        s.type = fs_job_status::kind::rebuild;
        s.paused = r->paused;
        s.zone = r->zone;
        s.copied_bytes = r->copied_bytes;
    }
    else if (auto m = array.maintenance_status())
    {
        require(m->kind == stripe_maintenance_kind::scrub, errc::unsupported, "offline rebalance in progress");
        s.type = fs_job_status::kind::scrub;
        s.paused = m->paused;
        s.zone = m->zone;
        s.repair_kib_per_second = m->repair_kib_per_second;
    }
    return s;
}

void fs_jobs::drain()
{
    fs_.require_writable();
    require(!fs_.stop_waiters_, errc::unavailable, "mount is stopping");
    require(status().type == fs_job_status::kind::idle, errc::resource, "another native job is active");
    // An intact HDD checkpoint is required before the old member retires.
    // T1 and the append window cannot be reconstructed from this checkpoint.
    fs_.sync();
    fs_.array_.drain_resets();
}

void fs_jobs::begin_scrub(std::uint32_t repair_kib_per_second)
{
    try
    {
        drain();
        fs_.array_.begin_maintenance(stripe_maintenance_kind::scrub, repair_kib_per_second);
    }
    catch (...)
    {
        if (fs_.writable_ && !fs_.enrolling_ && !fs_.array_.writable())
        {
            fail_job();
        }
        throw;
    }
}

void fs_jobs::begin_replacement(const std::map<std::uint32_t, stripe_replacement>& replacements)
{
    if (fs_.stage_)
    {
        for (const auto& [slot, target] : replacements)
        {
            require(
                target.metadata && target.metadata->identity() != fs_.stage_->device->identity(),
                errc::invalid,
                "replacement must not alias filesystem staging"
            );
        }
    }
    try
    {
        drain();
        auto context = fs_.array_.index_context(fs_.index_);
        fs_.array_.begin_replacement(replacements, fs_.lease_);
        fs_.enrollment_context_ = std::move(context);
        fs_.enrolling_ = true;
    }
    catch (...)
    {
        if (fs_.writable_ && !fs_.enrolling_ && !fs_.array_.writable())
        {
            fail_job();
        }
        throw;
    }
}

bool fs_jobs::prepare_mount_step(stripe_array& array, const std::string& volume, std::size_t max_bytes)
{
    const auto index = "fs/" + volume;
    require(array.has_index(index), errc::invalid, "missing shoraFS index");
    if (ready(array, index))
    {
        return true;
    }
    check_budget(array, max_bytes);
    auto job = array.rebuild_status();
    if (!job)
    {
        throw error(errc::read_only, "filesystem requires writable native members");
    }
    if (job->paused)
    {
        // An offline pause may have been recorded between the membership
        // commit and enrollment of this volume's index. Preserve the pause.
        array.prepare_index_step();
    }
    else
    {
        array.step_rebuild(max_bytes);
    }
    return ready(array, index);
}

bool fs_jobs::step(std::size_t max_bytes)
{
    require(fs_.writable_, errc::read_only, "read-only filesystem");
    require(!fs_.job_failed_, errc::io, "native job failed");
    auto& array = fs_.array_;
    const auto s = status();
    if (s.type == fs_job_status::kind::idle)
    {
        return true;
    }
    check_budget(array, max_bytes);
    if (s.paused)
    {
        return false;
    }
    try
    {
        if (s.type == fs_job_status::kind::scrub)
        {
            return array.step_maintenance(max_bytes);
        }
        const bool done = array.step_rebuild(max_bytes);
        if (fs_.enrolling_ && ready(array, fs_.index_))
        {
            // Native recovery reinstalls its mappings and index objects.
            // The in-memory inode graph must still name the same transaction.
            require(
                fs_.enrollment_context_ == array.index_context(fs_.index_),
                errc::corrupt,
                "filesystem state changed during member enrollment"
            );
            fs_.enrollment_context_.clear();
            fs_.enrolling_ = false;
            fs_.job_change_.notify_all();
        }
        require(!done || !fs_.enrolling_, errc::corrupt, "rebuild ended before index enrollment");
        return done;
    }
    catch (...)
    {
        fail_job();
        throw;
    }
}

void fs_jobs::pause(bool paused)
{
    fs_.require_writable();
    const auto s = status();
    require(s.type != fs_job_status::kind::idle, errc::invalid, "no active native job");
    try
    {
        if (s.type == fs_job_status::kind::scrub)
        {
            fs_.array_.pause_maintenance(paused);
        }
        else
        {
            fs_.array_.pause_rebuild(paused);
        }
    }
    catch (...)
    {
        fail_job();
        throw;
    }
}

void fs_jobs::cancel_scrub()
{
    fs_.require_writable();
    require(status().type == fs_job_status::kind::scrub, errc::invalid, "only a scrub can be cancelled");
    try
    {
        fs_.array_.cancel_maintenance();
    }
    catch (...)
    {
        fail_job();
        throw;
    }
}
} // namespace tau::shora
