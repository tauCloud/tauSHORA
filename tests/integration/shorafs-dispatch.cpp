// Test transport for shorafs-kernel-cache.py. Only the shorafs_dispatch
// target substitutes pipes for the mount. libfuse runs its regular loop.
#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <sys/uio.h>
#include <unistd.h>

#include <fuse_lowlevel.h>

// GNU ld's --wrap convention applies only to the linker symbols.
extern "C" int dispatch_mount(fuse_session*, const char*) asm("__wrap_fuse_session_mount");
extern "C" void dispatch_unmount(fuse_session*) asm("__wrap_fuse_session_unmount");

int dispatch_mount(fuse_session* session, const char*)
{
    fuse_custom_io io{};
    io.writev = [](int, iovec* data, int count, void*) { return ::writev(STDOUT_FILENO, data, count); };
    io.read = [](int, void* data, std::size_t size, void*) -> ssize_t
    {
        // The first field of fuse_in_header includes the header itself.
        // Serialize input framing when several libfuse workers are reading.
        static std::mutex input;
        const std::scoped_lock lock(input);
        std::uint32_t length = 0;
        if (std::fread(&length, sizeof(length), 1, stdin) != 1)
        {
            errno = ENODEV; // end of session
            return -1;
        }
        if (length < sizeof(length) || length > size
            || std::fread(static_cast<char*>(data) + sizeof(length), 1, length - sizeof(length), stdin)
                   != length - sizeof(length))
        {
            errno = EIO;
            return -1;
        }
        std::memcpy(data, &length, sizeof(length));
        return length;
    };
    return fuse_session_custom_io(session, &io, STDIN_FILENO);
}

void dispatch_unmount(fuse_session*)
{
    // The session owns the input file descriptor.
}
