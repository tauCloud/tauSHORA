#pragma once

struct fuse_session;

namespace tau::shora::cli
{
// Only the receiving worker can pass the turn. Standalone logged_mount
// users and the libfuse loops have no receiver to pass.
inline thread_local void (*pass_receiver)() = nullptr;

inline void yield_receiver()
{
    if (pass_receiver)
    {
        pass_receiver();
    }
}

int log_loop(fuse_session* session, unsigned workers);
} // namespace tau::shora::cli
