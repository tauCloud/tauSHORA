#pragma once

#include <mutex>

struct fuse_session;
struct fuse_req;

namespace tau::shora::write_log
{
struct prepared_page;
} // namespace tau::shora::write_log

namespace tau::shora::cli
{
// Only the receiving worker can pass the turn. Standalone logged_mount
// users and the libfuse loops have no receiver to pass.
inline thread_local void (*pass_receiver)() = nullptr;

// True if no other packet waits for the thread that owns reception.
inline thread_local bool (*receiver_quiet)() = nullptr;

inline void yield_receiver()
{
    if (pass_receiver)
    {
        pass_receiver();
    }
}

// Valid only during synchronous dispatch of one eligible packet. A
// successful callback can lend its guard and reply to the same thread.
struct write_batch
{
    const write_log::prepared_page* image = nullptr;
    std::unique_lock<std::mutex> guard;
    fuse_req* reply = nullptr;
};

inline thread_local write_batch* combining = nullptr;

int log_loop(fuse_session* session, unsigned workers, unsigned limit);
} // namespace tau::shora::cli
