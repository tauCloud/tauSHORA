// Test transport for shorafs-kernel-cache.py. Only the shorafs_dispatch
// target substitutes pipes for the mount. libfuse runs its regular loop.
#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>

#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <fuse_lowlevel.h>

// GNU ld's --wrap convention applies only to the linker symbols.
extern "C" int dispatch_mount(fuse_session*, const char*) asm("__wrap_fuse_session_mount");
extern "C" void dispatch_unmount(fuse_session*) asm("__wrap_fuse_session_unmount");

// The crash test arms a symlink to one member or log leg after
// bootstrapping. Stop at its next barrier until the driver kills us.
// Never turn a failed or interrupted barrier into a successful one.
extern "C" int dispatch_sync(int) asm("__wrap_fsync");
extern "C" int real_sync(int) asm("__real_fsync");

int dispatch_sync(int fd)
{
    if (const auto* path = std::getenv("SHORAFS_TEST_BARRIER"))
    {
        struct stat target{};
        struct stat file{};
        if (!::stat(path, &target) && !::fstat(fd, &file) && target.st_dev == file.st_dev
            && target.st_ino == file.st_ino)
        {
            const auto* env = std::getenv("SHORAFS_TEST_SOCKET");
            if (env)
            {
                const std::string_view value(env);
                int socket = -1;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), socket);
                if (parsed.ec == std::errc{} && ::write(socket, "B", 1) == 1)
                {
                    char reply{};
                    if (::read(socket, &reply, 1) != 1)
                    {
                        errno = EIO;
                        return -1;
                    }
                }
            }
        }
    }
    return real_sync(fd);
}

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
