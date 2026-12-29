#pragma once

#include <tau/shora/fs/shora_fs.hpp>

#include <chrono>
#include <mutex>

namespace tau::shora
{
struct fs_job_status
{
    enum class kind
    {
        idle,
        scrub,
        rebuild
    };
    kind type = kind::idle;
    bool paused = false, enrolling = false, writable = false;
    std::uint32_t zone = 0, zones = 0;
    std::uint64_t copied_bytes = 0;
    bool failed = false;
    std::uint32_t repair_kib_per_second = 0;
};

// A non-owning view. The mount owner serializes each call with foreground
// access using fs_maintenance::acquire(), releasing it between steps. Job
// intent lives on the array and the temporary write gate lives on the mount.
class fs_jobs
{
public:
    explicit fs_jobs(shora_fs& fs)
        : fs_(fs)
    {
    }

    void begin_scrub(std::uint32_t repair_kib_per_second = 0);
    void begin_replacement(const std::map<std::uint32_t, stripe_replacement>& replacements);
    bool step(std::size_t max_bytes = 1_MiB);
    void pause(bool paused);
    void cancel_scrub();
    fs_job_status status() const;

    // Before a writable mount only. Call until true. A completed enrollment
    // leaves the remaining data rebuild (including a pause) to the mount.
    static bool prepare_mount_step(stripe_array& array, const std::string& volume, std::size_t max_bytes = 1_MiB);

    // Call before looking up any mutable request state: waiting releases
    // the owner's lock and pointers into the filesystem may change.
    void wait_writable(
        std::unique_lock<std::mutex>& hold,
        std::chrono::milliseconds timeout = std::chrono::seconds(5)
    ) const;
    void stop_waiters();

private:
    shora_fs& fs_;
    void drain();
    void fail_job();
};
} // namespace tau::shora
