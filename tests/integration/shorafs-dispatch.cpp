// Test transport for shorafs-kernel-cache.py. Only the shorafs_dispatch
// target substitutes pipes for the mount. Both loops run the real callbacks.
#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <tau/shora/device/file_device.hpp>
#include "../../apps/shorafs/logged_mount.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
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

// Arm only after assembly. Match the four disposable regular files by
// inode so direct scratch, cache and FUSE writes cannot consume a fault.
std::array<struct stat, 4> members{};
std::atomic<bool> armed = false;
std::atomic<unsigned> events = 0;
unsigned inject = 0;
const bool mounted = std::getenv("SHORAFS_TEST_MOUNT") != nullptr;

bool fail_member(int fd, const char* op)
{
    if (!armed)
    {
        return false;
    }
    struct stat file{};
    if (!::fstat(fd, &file))
    {
        for (const auto& member : members)
        {
            if (member.st_dev == file.st_dev && member.st_ino == file.st_ino)
            {
                const auto event = ++events;
                std::fprintf(stderr, "member event %u %s%s\n", event, op, event == inject ? " failed" : "");
                if (event == inject)
                {
                    errno = EIO;
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

const bool measure = std::getenv("SHORAFS_DISPATCH_PROFILE") != nullptr;

// Stretch every device barrier. On a memory disk the installer would
// otherwise finish before a second request can arrive.
void delay_barrier()
{
    static const auto delay = []
    {
        unsigned us = 0;
        if (const auto* value = std::getenv("SHORAFS_TEST_DELAY"))
        {
            std::from_chars(value, value + std::strlen(value), us);
        }
        return std::chrono::microseconds(us);
    }();
    std::this_thread::sleep_for(delay);
}

const char* const trace_leg = std::getenv("SHORAFS_TRACE_LEG");
const bool transfers = std::getenv("SHORAFS_TRACE_TRANSFERS") != nullptr;

void trace_transfer(int fd, char op, std::size_t size, off_t offset)
{
    struct stat file{};
    if (transfers && !::fstat(fd, &file))
    {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
        std::fprintf(
            stderr,
            "transfer %lld %llu %c %lld %zu\n",
            static_cast<long long>(ns),
            static_cast<unsigned long long>(file.st_ino),
            op,
            static_cast<long long>(offset),
            size
        );
    }
}

const char* const timeline = std::getenv("SHORAFS_TEST_TIMELINE");
const char* const timed_leg = std::getenv("SHORAFS_TEST_TIMED_LEG");
const bool costs = std::getenv("SHORAFS_DISPATCH_COST") != nullptr;
thread_local unsigned long long packet = 0;
const auto leg = []() noexcept
{
    struct stat file{};
    const auto* name = trace_leg ? trace_leg : timed_leg;
    if (name && ::stat(name, &file))
    {
        std::abort();
    }
    return file;
}();

bool on_leg(int fd)
{
    struct stat file{};
    return !::fstat(fd, &file) && file.st_dev == leg.st_dev && file.st_ino == leg.st_ino;
}

long long cpu_ns()
{
    timespec time{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
    return time.tv_sec * 1'000'000'000LL + time.tv_nsec;
}

// Binary per-thread traces for the gap probe. No file writes or shared
// trace lock in the measured interval. Record scheduler counters so a
// preemption inside a critical section can be distinguished from CPU.
thread_local pthread_mutex_t* installer_guard = nullptr;

struct history
{
    struct sample
    {
        std::uint64_t wall, id, cpu, written_ns, written_bytes;
        std::uint32_t voluntary, preemptions, event, calls;
    };

    std::vector<sample> entries;

    history()
    {
        entries.reserve(1U << 20);
    }

    history(const history&) = delete;
    history& operator=(const history&) = delete;
    history(history&&) = delete;
    history& operator=(history&&) = delete;

    ~history()
    {
        const auto path = std::string(timeline) + "/" + std::to_string(::gettid());
        auto* out = std::fopen(path.c_str(), "wb");
        if (!out || std::fwrite(entries.data(), sizeof(sample), entries.size(), out) != entries.size()
            || std::fclose(out))
        {
            std::abort();
        }
    }
};

struct transfers_taken
{
    std::uint64_t ns = 0, bytes = 0;
    unsigned calls = 0;
};

thread_local transfers_taken writes;

void mark(unsigned event)
{
    static thread_local history log;
    rusage usage{};
    ::getrusage(RUSAGE_THREAD, &usage);
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    log.entries.push_back(
        {static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()),
         packet,
         static_cast<std::uint64_t>(cpu_ns()),
         writes.ns,
         writes.bytes,
         static_cast<std::uint32_t>(usage.ru_nvcsw),
         static_cast<std::uint32_t>(usage.ru_nivcsw),
         event,
         writes.calls}
    );
}

// On a single leg the body flush identifies a commit. Publishing
// either head (including a floor release) does not count again.
thread_local bool body = false;
// Stretch a real guard release while the submission or wait is live.
thread_local pthread_mutex_t* park_guard = nullptr;
bool rendezvous();
} // namespace

// Single-leg packet experiment. The first leg runs on the caller.
// Zero identifies work outside a callback, including the installer.
namespace tau::shora::cli
{
void park_at_unlock(std::mutex& guard, const char* variable)
{
    if (const auto* path = std::getenv(variable); path && !::access(path, F_OK))
    {
        park_guard = guard.native_handle();
    }
}

void trace_installer(std::mutex& guard)
{
    if (timeline)
    {
        installer_guard = guard.native_handle();
    }
}

void trace_wait(const char* event)
{
    if (timeline)
    {
        const std::string_view name(event);
        if (name == "guard" || name == "locked" || name == "turn" || name == "done" || name == "schedule")
        {
            mark(static_cast<unsigned>(name.front()));
        }
    }
    if (trace_leg)
    {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
        std::fprintf(stderr, "wait %lld %d %llu %s\n", static_cast<long long>(ns), ::gettid(), packet, event);
    }
}
} // namespace tau::shora::cli

// Observe even the short reentries within a turn. Only the installer
// thread has a registered request mutex.
extern "C" int trace_lock(pthread_mutex_t*) asm("__wrap_pthread_mutex_lock");
extern "C" int trace_unlock(pthread_mutex_t*) asm("__wrap_pthread_mutex_unlock");
extern "C" int real_lock(pthread_mutex_t*) asm("__real_pthread_mutex_lock");
extern "C" int real_unlock(pthread_mutex_t*) asm("__real_pthread_mutex_unlock");

int trace_lock(pthread_mutex_t* mutex)
{
    const auto result = real_lock(mutex);
    if (installer_guard == mutex && !result)
    {
        mark('L');
    }
    return result;
}

int trace_unlock(pthread_mutex_t* mutex)
{
    if (installer_guard == mutex)
    {
        mark('U');
    }
    const auto result = real_unlock(mutex);
    if (park_guard == mutex && !result)
    {
        park_guard = nullptr;
        rendezvous();
    }
    return result;
}

// GNU ld's --wrap convention applies only to the linker symbols.
extern "C" void dispatch_process(fuse_session*, const fuse_buf*) asm("__wrap_fuse_session_process_buf");
extern "C" void real_process(fuse_session*, const fuse_buf*) asm("__real_fuse_session_process_buf");
extern "C" int dispatch_mount(fuse_session*, const char*) asm("__wrap_fuse_session_mount");
extern "C" void dispatch_unmount(fuse_session*) asm("__wrap_fuse_session_unmount");

extern "C" int real_mount(fuse_session*, const char*) asm("__real_fuse_session_mount");
extern "C" void real_unmount(fuse_session*) asm("__real_fuse_session_unmount");
extern "C" ssize_t dispatch_write(int, const void*, size_t, off_t) asm("__wrap_pwrite");
extern "C" ssize_t real_write(int, const void*, size_t, off_t) asm("__real_pwrite");
extern "C" ssize_t dispatch_fua(int, const iovec*, int, off_t, int) asm("__wrap_pwritev2");
extern "C" ssize_t real_fua(int, const iovec*, int, off_t, int) asm("__real_pwritev2");

// The crash test arms a symlink to one member or log leg after
// bootstrapping. Stop at its next barrier until the driver kills us.
// Never turn a failed or interrupted barrier into a successful one.
extern "C" int dispatch_sync(int) asm("__wrap_fsync");
extern "C" int real_sync(int) asm("__real_fsync");

extern "C" ssize_t dispatch_read(int, void*, size_t, off_t) asm("__wrap_pread");
extern "C" ssize_t real_read(int, void*, size_t, off_t) asm("__real_pread");

namespace
{
bool rendezvous()
{
    const auto* env = std::getenv("SHORAFS_TEST_SOCKET");
    if (env)
    {
        tau::shora::cli::trace_wait("delay");
        const std::string_view value(env);
        int socket = -1;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), socket);
        if (parsed.ec == std::errc{} && ::write(socket, "B", 1) == 1)
        {
            char reply{};
            if (::read(socket, &reply, 1) != 1)
            {
                errno = EIO;
                return false;
            }
            tau::shora::cli::trace_wait("resume");
        }
    }
    return true;
}

bool wait_for_driver(int fd, const char* variable)
{
    if (const auto* path = std::getenv(variable))
    {
        struct stat target{};
        struct stat file{};
        if (!::stat(path, &target) && !::fstat(fd, &file) && target.st_dev == file.st_dev
            && target.st_ino == file.st_ino)
        {
            return rendezvous();
        }
    }
    return true;
}
} // namespace

ssize_t dispatch_write(int fd, const void* bytes, size_t size, off_t offset)
{
    trace_transfer(fd, 'W', size, offset);
    if (costs && trace_leg && on_leg(fd))
    {
        constexpr auto first = tau::shora::file_device::data_offset + 2 * tau::shora::write_log::block_bytes;
        body = std::cmp_greater_equal(offset, first);
    }
    // The remap test arms this before mount. Let recovery flush the
    // certificates and stop at the first write to the spare.
    const bool timed = timeline && timed_leg && on_leg(fd);
    using clock = std::chrono::steady_clock;
    const auto start = timed ? clock::now() : clock::time_point{};
    const auto result = !wait_for_driver(fd, "SHORAFS_TEST_WRITE") || fail_member(fd, "write")
                            ? -1
                            : real_write(fd, bytes, size, offset);
    if (timed)
    {
        writes.ns += std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count();
        writes.bytes += size;
        ++writes.calls;
    }
    return result;
}

// A fenced inline certificate replaces the second flush with FUA.
ssize_t dispatch_fua(int fd, const iovec* data, int count, off_t offset, int flags)
{
    delay_barrier();
    using tau::shora::cli::trace_wait;
    if (count == 1)
    {
        trace_transfer(fd, 'D', data->iov_len, offset);
    }
    const bool log = trace_leg && on_leg(fd);
    if (log)
    {
        constexpr auto first = tau::shora::file_device::data_offset + 2 * tau::shora::write_log::block_bytes;
        trace_wait(costs && std::cmp_greater_equal(offset, first) ? "commit" : "log");
    }
    const auto result = !wait_for_driver(fd, "SHORAFS_TEST_BARRIER") || fail_member(fd, "fua")
                            ? -1
                            : real_fua(fd, data, count, offset, flags);
    if (log)
    {
        const auto saved = errno;
        trace_wait("flushed");
        errno = saved;
    }
    return result;
}

ssize_t dispatch_read(int fd, void* bytes, size_t size, off_t offset)
{
    trace_transfer(fd, 'R', size, offset);
    // Cover every copy, including merged requests and recovery reads.
    if (const auto* gate = std::getenv("SHORAFS_TEST_DEMAND");
        gate && armed && !::access(gate, F_OK) && (size == 4096) == (std::getenv("SHORAFS_TEST_INDEX") != nullptr))
    {
        struct stat file{};
        if (!::fstat(fd, &file)
            && std::ranges::any_of(
                members,
                [&](const auto& member) { return file.st_dev == member.st_dev && file.st_ino == member.st_ino; }
            ))
        {
            static std::once_flag once;
            std::call_once(once, rendezvous);
        }
    }
    if (size == 65536 && std::getenv("SHORAFS_TEST_SLOW_READ"))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (costs && trace_leg)
    {
        tau::shora::cli::trace_wait(on_leg(fd) ? "log_read" : "drive_read");
    }
    // Arm a data shard or a metadata page independently after mount.
    if (((size == 4608 || size == 8192) && !wait_for_driver(fd, "SHORAFS_TEST_LOG_READ"))
        || (size == 65536 && !wait_for_driver(fd, "SHORAFS_TEST_READ"))
        || (size > 65536 && !wait_for_driver(fd, "SHORAFS_TEST_SCAN"))
        || (size == 4096 && !wait_for_driver(fd, "SHORAFS_TEST_METADATA")))
    {
        return -1;
    }
    return real_read(fd, bytes, size, offset);
}

int dispatch_sync(int fd)
{
    delay_barrier();
    using tau::shora::cli::trace_wait;
    if (trace_leg)
    {
        trace_wait(on_leg(fd) ? (body ? "commit" : "log") : "member");
        body = false;
    }
    const auto result = !wait_for_driver(fd, "SHORAFS_TEST_BARRIER") || fail_member(fd, "flush") ? -1 : real_sync(fd);
    const auto saved = errno;
    trace_wait("flushed");
    errno = saved;
    return result;
}

// The logged loop can receive other packets before processing a sync,
// and a spare can take the next receive. Attribute CPU and wait events
// to the actual callback. Stock libfuse loops use the read hook below.
void dispatch_process(fuse_session* session, const fuse_buf* buf)
{
    if ((!trace_leg && !costs && !timeline) || (buf->flags & FUSE_BUF_IS_FD) || buf->size < 16)
    {
        real_process(session, buf);
        return;
    }
    std::memcpy(&packet, static_cast<const char*>(buf->mem) + 8, sizeof(packet));
    if (timeline)
    {
        mark('P');
    }
    if (const auto* gate = std::getenv("SHORAFS_TEST_BATCH"); gate && !::access(gate, F_OK))
    {
        rendezvous();
    }
    const auto start = costs ? cpu_ns() : 0;
    real_process(session, buf);
    if (costs)
    {
        std::fprintf(stderr, "cpu %llu %lld\n", packet, cpu_ns() - start);
    }
    packet = 0;
}

int dispatch_mount(fuse_session* session, const char* directory)
{
    if (const auto* path = std::getenv("SHORAFS_TEST_MEMBERS"))
    {
        for (unsigned i = 0; i < members.size(); ++i)
        {
            const auto name = std::string(path) + "/member-" + std::to_string(i);
            if (::stat(name.c_str(), &members[i]) || !S_ISREG(members[i].st_mode))
            {
                return -1;
            }
        }
        if (const auto* value = std::getenv("SHORAFS_TEST_FAIL"))
        {
            std::from_chars(value, value + std::strlen(value), inject);
        }
        armed = true;
    }
    if (mounted)
    {
        return real_mount(session, directory);
    }
    // Keep poll on the request fd in sync with the next packet.
    std::setvbuf(stdin, nullptr, _IONBF, 0);
    static const bool packets = []
    {
        struct stat status{};
        return !::fstat(STDIN_FILENO, &status) && S_ISSOCK(status.st_mode);
    }();
    fuse_custom_io io{};
    io.writev = [](int, iovec* data, int count, void*)
    {
        static std::mutex output;
        const std::scoped_lock lock(output);
        if (timeline)
        {
            mark('B');
        }
        const auto result = ::writev(STDOUT_FILENO, data, count);
        if (timeline)
        {
            mark('R');
        }
        return result;
    };
    io.read = [](int, void* data, std::size_t size, void*) -> ssize_t
    {
        if (timeline)
        {
            mark('F');
        }
        static thread_local long long start = 0;
        if (costs && packet)
        {
            std::fprintf(stderr, "cpu %llu %lld\n", packet, cpu_ns() - start);
        }
        packet = 0;
        static thread_local profile timing;
        if (measure)
        {
            timing.finish();
        }
        if (packets)
        {
            const auto n = ::read(STDIN_FILENO, data, size);
            if (n)
            {
                return n;
            }
            errno = ENODEV;
            return -1;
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
        if ((trace_leg || costs) && length >= 16 && !tau::shora::cli::pass_receiver)
        {
            std::memcpy(&packet, static_cast<char*>(data) + 8, sizeof(packet));
            if (costs)
            {
                start = cpu_ns();
            }
        }
        if (measure && length >= 8)
        {
            timing.begin(data);
        }
        return length;
    };
    return fuse_session_custom_io(session, &io, STDIN_FILENO);
}

void dispatch_unmount(fuse_session* session)
{
    armed = false;
    if (mounted)
    {
        real_unmount(session);
    }
    // On pipes the session owns the input file descriptor.
}
