#pragma once
#include <tau/shora/control/control.hpp>
#include <tau/shora/fs/jobs.hpp>
#include <tau/shora/fs/maintenance.hpp>

#include <atomic>

namespace tau::shora::cli
{
class request_stats;
class member_stats;

// One thread owns the control socket and the native job cursor. It never
// waits for clients with the foreground lock held. The filesystem and
// maintenance guard outlive this owner.
class fs_admin
{
public:
    fs_admin(
        shora_fs& fs,
        fs_maintenance& maintenance,
        stripe_array& array,
        std::string volume,
        bool physical,
        const std::string& socket,
        const char* directory,
        request_stats* requests,
        const member_stats* members,
        unsigned uring_depth
    );
    void start();
    void finish();
    void stop_sampling() noexcept;
    // Caller holds the foreground guard.
    shora_fs::history_point sample();

private:
    shora_fs& fs_;
    fs_jobs jobs_;
    fs_maintenance& maintenance_;
    stripe_array& array_;
    std::string volume_;
    bool physical_;
    request_stats* requests_;
    const member_stats* members_;
    unsigned uring_depth_;
    std::unique_ptr<control_server> server_;
    std::exception_ptr failure_;
    bool active_ = false;
    std::atomic<bool> sampling_ = false;
    std::uint64_t last_sample_ = 0;
    std::jthread worker_;
    void tick();
    void run(std::stop_token stop);
    std::string command(const std::vector<std::string>& args);
    std::string status();
    stripe_replacement open_target(const std::string& path) const;
};
} // namespace tau::shora::cli
