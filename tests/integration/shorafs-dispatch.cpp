// Test transport for shorafs-kernel-cache.py. Only the shorafs_dispatch
// target substitutes pipes for the mount. libfuse runs its regular loop.
#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <fuse_lowlevel.h>

namespace
{
// In the single-worker loop, exclude the input wait but include
// libfuse decoding, replies and the rest of the callback after reply.
struct profile
{
    struct sample
    {
        long count = 0, sleeps = 0, voluntary = 0, preempted = 0;
        std::int64_t ns = 0;
    };

    using clock = std::chrono::steady_clock;
    std::array<sample, 64> totals{};
    rusage start{};
    clock::time_point entered;
    unsigned opcode = 0;

    void finish()
    {
        const auto elapsed = clock::now() - entered;
        rusage end{};
        getrusage(RUSAGE_THREAD, &end);
        if (opcode && opcode < totals.size())
        {
            auto& s = totals[opcode];
            ++s.count;
            s.ns += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            s.voluntary += end.ru_nvcsw - start.ru_nvcsw;
            s.preempted += end.ru_nivcsw - start.ru_nivcsw;
        }
        start = end;
        opcode = 0;
    }

    void begin(const void* data)
    {
        std::memcpy(&opcode, static_cast<const char*>(data) + 4, sizeof(opcode));
        const auto before = start.ru_nvcsw;
        getrusage(RUSAGE_THREAD, &start);
        if (opcode < totals.size())
        {
            totals[opcode].sleeps += start.ru_nvcsw - before;
        }
        entered = clock::now();
    }

    void report() const
    {
        for (unsigned i = 0; i < totals.size(); ++i)
        {
            const auto& s = totals[i];
            if (s.count)
            {
                std::fprintf(
                    stderr,
                    "packet %u %ld %lld %ld %ld %ld\n",
                    i,
                    s.count,
                    static_cast<long long>(s.ns),
                    s.sleeps,
                    s.voluntary,
                    s.preempted
                );
            }
        }
    }
};

const bool measure = std::getenv("SHORAFS_DISPATCH_PROFILE") != nullptr;
} // namespace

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
        static thread_local profile timing;
        if (measure)
        {
            timing.finish();
        }
        // The first field of fuse_in_header includes the header itself.
        // Serialize input framing when several libfuse workers are reading.
        static std::mutex input;
        const std::scoped_lock lock(input);
        std::uint32_t length = 0;
        if (std::fread(&length, sizeof(length), 1, stdin) != 1)
        {
            if (measure)
            {
                timing.report();
            }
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
        if (measure && length >= 8)
        {
            timing.begin(data);
        }
        return length;
    };
    return fuse_session_custom_io(session, &io, STDIN_FILENO);
}

void dispatch_unmount(fuse_session*)
{
    // The session owns the input file descriptor.
}
