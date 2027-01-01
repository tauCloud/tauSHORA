#include <tau/shora/device/discovery.hpp>
#include <tau/shora/device/file_device.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#endif
#include <sys/uio.h>
#include <unistd.h>

namespace tau::shora
{
namespace
{
// A full 65,536-zone member at 256 MiB per zone plus its conventional prefix.
constexpr std::uint64_t max_size = 1ULL << 45;

struct owned_fd
{
    int fd = -1;

    explicit owned_fd(int value = -1)
        : fd(value)
    {
    }

    owned_fd(const owned_fd&) = delete;
    owned_fd& operator=(const owned_fd&) = delete;

    ~owned_fd()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }

    int release()
    {
        auto result = fd;
        fd = -1;
        return result;
    }
};

std::string io_error(const char* operation)
{
    return std::string(operation) + ": " + std::strerror(errno);
}

// The codec owns byte vectors. Only direct log handles need an aligned
// transfer buffer. Its lifetime ends with the synchronous syscall.
struct transfer
{
    std::unique_ptr<void, decltype(&std::free)> storage{nullptr, std::free};

    std::span<std::uint8_t> allocate(std::size_t length)
    {
        void* ptr = nullptr;
        require(::posix_memalign(&ptr, 4096, length) == 0, errc::resource, "log transfer buffer");
        storage.reset(ptr);
        return {static_cast<std::uint8_t*>(ptr), length};
    }

    std::span<const std::uint8_t> prepare(std::uint32_t alignment, std::span<const std::uint8_t> bytes)
    {
        if (alignment == 1)
        {
            return bytes;
        }
        auto data = allocate(bytes.size());
        std::ranges::copy(bytes, data.begin());
        return data;
    }
};

void read_all(int fd, std::uint64_t offset, std::span<std::uint8_t> buffer)
{
    while (!buffer.empty())
    {
        auto result = ::pread(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        if (result < 0 && errno == EINTR)
        {
            continue;
        }
        require(result > 0, errc::io, result == 0 ? "unexpected end of device file" : io_error("pread"));
        offset += static_cast<std::size_t>(result);
        buffer = buffer.subspan(static_cast<std::size_t>(result));
    }
}

void write_all(int fd, std::uint64_t offset, std::span<const std::uint8_t> buffer)
{
    while (!buffer.empty())
    {
        auto result = ::pwrite(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        if (result < 0 && errno == EINTR)
        {
            continue;
        }
        require(result > 0, errc::io, result == 0 ? "zero-length device write" : io_error("pwrite"));
        offset += static_cast<std::size_t>(result);
        buffer = buffer.subspan(static_cast<std::size_t>(result));
    }
}

void persist(int fd)
{
    int result;
    do
    {
        result = ::fsync(fd);
    } while (result < 0 && errno == EINTR);
    require(result == 0, errc::io, io_error("fsync"));
}

void lock_file(int fd, bool writable, bool block = false)
{
    require(
        ::flock(fd, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0,
        errc::resource,
        "device file is already in use"
    );
    struct stat st{};
    if (block)
    {
        require(::fstat(fd, &st) == 0 && S_ISBLK(st.st_mode), errc::invalid, "expected a block log");
        return;
    }
    require(::fstat(fd, &st) == 0 && S_ISREG(st.st_mode), errc::invalid, "file adapter requires a regular file");
    require(st.st_nlink == 1, errc::invalid, "hard-linked device files are not supported");
}

byte_buffer header(const std::string& id, std::uint64_t size)
{
    encoder e;
    e.string("tauSHORA-file-device");
    e.u32(1);
    e.string(id);
    e.u64(size);
    e.u64(file_device::data_offset);
    auto bytes = frame(e.bytes);
    bytes.resize(file_device::header_size);
    return bytes;
}

std::optional<std::pair<std::string, std::uint64_t>> read_header(int fd, std::uint64_t offset)
{
    try
    {
        byte_buffer bytes(file_device::header_size);
        read_all(fd, offset, bytes);
        auto payload = unframe(bytes);
        decoder d{payload};
        require(d.string() == "tauSHORA-file-device" && d.u32() == 1, errc::corrupt, "unknown file device format");
        auto id = d.string();
        auto size = d.u64();
        require(
            id.size() == 36 && size >= 4096 && size <= max_size && d.u64() == file_device::data_offset,
            errc::corrupt,
            "invalid file device header"
        );
        d.end();
        return std::make_pair(id, size);
    }
    catch (const error&)
    {
        return {};
    }
}

struct geometry
{
    std::uint64_t size = 0;
    std::uint32_t logical = 0, physical = 0;
};

geometry block_geometry(int fd)
{
#ifdef __linux__
    geometry g;
    int offset = 0;
    require(
        ::ioctl(fd, BLKGETSIZE64, &g.size) == 0 && ::ioctl(fd, BLKSSZGET, &g.logical) == 0
            && ::ioctl(fd, BLKPBSZGET, &g.physical) == 0 && ::ioctl(fd, BLKALIGNOFF, &offset) == 0,
        errc::io,
        "cannot query log device"
    );
    require(offset == 0, errc::unsupported, "misaligned log device");
    require(
        (g.logical == 512 || g.logical == 4096) && g.physical >= g.logical && 4096 % g.physical == 0,
        errc::unsupported,
        "unsupported log sector size"
    );
    return g;
#else
    (void)fd;
    throw error(errc::unsupported, "block logs require Linux");
#endif
}
} // namespace

std::string random_uuid()
{
    byte_buffer bytes(16);
    std::size_t done = 0;
    while (done < bytes.size())
    {
        auto count = ::getrandom(bytes.data() + done, bytes.size() - done, 0);
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        require(count > 0, errc::io, io_error("getrandom"));
        done += static_cast<std::size_t>(count);
    }
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    const char* hex = "0123456789abcdef";
    std::string id;
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10)
        {
            id += '-';
        }
        id += hex[bytes[i] >> 4];
        id += hex[bytes[i] & 15];
    }
    return id;
}

std::shared_ptr<file_device> file_device::create(const std::string& path, std::uint64_t bytes)
{
    require(bytes >= 4096 && bytes <= max_size, errc::bounds, "invalid device file size");
    owned_fd file{::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)};
    require(file.fd >= 0, errc::io, io_error("create device file"));
    lock_file(file.fd, true);
    require(::ftruncate(file.fd, static_cast<off_t>(bytes + data_offset)) == 0, errc::io, io_error("ftruncate"));
    auto id = random_uuid();
    auto record = header(id, bytes);
    write_all(file.fd, 0, record);
    persist(file.fd);
    write_all(file.fd, header_size, record);
    persist(file.fd);
    auto parent = std::filesystem::path(path).parent_path();
    if (parent.empty())
    {
        parent = ".";
    }
    owned_fd directory{::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    require(directory.fd >= 0, errc::io, io_error("open device directory"));
    persist(directory.fd);
    return std::shared_ptr<file_device>(new file_device(file.release(), id, bytes, true));
}

std::shared_ptr<file_device> file_device::open(const std::string& path, bool writable)
{
    owned_fd file{::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    require(file.fd >= 0, errc::io, io_error("open device file"));
    lock_file(file.fd, writable);
    // O_NONBLOCK only keeps open() from stalling on a FIFO; I/O on the file, io_uring's included, blocks.
    require(
        ::fcntl(file.fd, F_SETFL, ::fcntl(file.fd, F_GETFL) & ~O_NONBLOCK) == 0,
        errc::io,
        io_error("clear O_NONBLOCK")
    );
    auto first = read_header(file.fd, 0);
    auto second = read_header(file.fd, header_size);
    require(!first || !second || first == second, errc::corrupt, "conflicting device bootstrap copies");
    auto [id, bytes] =
        first ? *first : require_value(second, errc::corrupt, "both device bootstrap copies are invalid");
    struct stat st{};
    require(
        ::fstat(file.fd, &st) == 0 && std::cmp_equal(st.st_size, bytes + data_offset),
        errc::corrupt,
        "device file length differs from bootstrap"
    );
    return std::shared_ptr<file_device>(new file_device(file.release(), id, bytes, writable));
}

std::shared_ptr<file_device> file_device::create_allocated_log(const std::string& path, std::uint64_t bytes)
{
    auto log = create(path, bytes);
    require(
        ::posix_fallocate(log->fd_, data_offset, static_cast<off_t>(bytes)) == 0,
        errc::io,
        "log allocation failed"
    );
    // Unwritten extents still need a metadata transaction on first use.
    const byte_buffer zeros(member_transfer);
    for (std::uint64_t offset = 0; offset < bytes; offset += zeros.size())
    {
        log->write(offset, std::span(zeros).first(std::min(bytes - offset, zeros.size())));
    }
    log->flush();
    return log;
}

void file_device::initialize_block_log(const std::string& path, std::uint64_t bytes)
{
    require(bytes >= 4096 && bytes <= max_size && bytes % 4096 == 0, errc::bounds, "invalid block log size");
    owned_fd file{::open(path.c_str(), O_RDWR | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
    require(file.fd >= 0, errc::io, "cannot exclusively open block log");
    lock_file(file.fd, true, true);
    const auto g = block_geometry(file.fd);
    require(g.size >= bytes + data_offset, errc::bounds, "short log device");
    byte_buffer scratch(member_transfer);
    for (std::uint64_t offset = 0; offset < bytes + data_offset; offset += scratch.size())
    {
        const auto data = std::span(scratch).first(std::min(bytes + data_offset - offset, scratch.size()));
        read_all(file.fd, offset, data);
        require(std::ranges::all_of(data, [](auto b) { return !b; }), errc::invalid, "block log range is not blank");
    }
    const auto record = header(random_uuid(), bytes);
    for (auto offset : {std::uint64_t{0}, header_size})
    {
        write_all(file.fd, offset, record);
        persist(file.fd);
    }
}

std::shared_ptr<file_device> file_device::open_log(const std::string& path, bool writable, bool direct)
{
    struct stat st{};
    require(::lstat(path.c_str(), &st) == 0, errc::io, "missing log path");
    std::shared_ptr<file_device> result;
    std::uint32_t unit = 1;
    if (S_ISBLK(st.st_mode))
    {
        owned_fd file{::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_EXCL | O_NOFOLLOW | O_CLOEXEC)};
        require(file.fd >= 0, errc::io, "cannot exclusively open block log");
        lock_file(file.fd, writable, true);
        const auto g = block_geometry(file.fd);
        const auto first = read_header(file.fd, 0);
        const auto second = read_header(file.fd, header_size);
        require(!first || !second || first == second, errc::corrupt, "conflicting block log labels");
        const auto& [id, size] = first ? *first : require_value(second, errc::corrupt, "missing block log labels");
        require(size % 4096 == 0 && size + data_offset <= g.size, errc::corrupt, "short block log");
        result.reset(new file_device(file.release(), id, size, writable));
        result->physical_ = g.physical;
        unit = g.physical;
    }
    else
    {
        result = open(path, writable);
        if (direct)
        {
#if defined(__linux__) && defined(STATX_DIOALIGN) && defined(SEEK_HOLE)
            struct statx info{};
            const auto fd = result->fd_;
            require(
                ::statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) == 0 && (info.stx_mask & STATX_DIOALIGN)
                    && info.stx_dio_mem_align && info.stx_dio_offset_align && 4096 % info.stx_dio_mem_align == 0
                    && 4096 % info.stx_dio_offset_align == 0,
                errc::unsupported,
                "unknown direct log alignment"
            );
            require(
                ::lseek(fd, data_offset, SEEK_HOLE) == static_cast<off_t>(data_offset + result->size_),
                errc::invalid,
                "direct log needs fully written extents"
            );
            // The bounce buffer satisfies memory alignment independently.
            unit = info.stx_dio_offset_align;
#else
            throw error(errc::unsupported, "direct log files require Linux DIO alignment reporting");
#endif
        }
    }
#ifdef __linux__
    if (unit > 1)
    {
        const auto fd = result->fd_;
        const auto flags = ::fcntl(fd, F_GETFL);
        require(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_DIRECT) == 0, errc::io, "cannot enable direct log I/O");
        result->alignment_ = unit;
    }
#else
    (void)unit;
#endif
    result->log_ = true;
    return result;
}

namespace
{
using writeback_clock = std::chrono::steady_clock;

std::uint64_t duration_ns(writeback_clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(writeback_clock::now() - start).count();
}

enum class page_op
{
    prior,
    submit,
    wait
};

void page_io(int fd, std::uint64_t offset, std::uint64_t bytes, page_op op)
{
#if defined(__linux__) && defined(SYNC_FILE_RANGE_WRITE)
    const unsigned flags = op == page_op::prior  ? SYNC_FILE_RANGE_WAIT_BEFORE
                           : op == page_op::wait ? SYNC_FILE_RANGE_WAIT_AFTER
                                                 : SYNC_FILE_RANGE_WRITE;
    int result;
    do
    {
        result = ::sync_file_range(fd, static_cast<off64_t>(offset), static_cast<off64_t>(bytes), flags);
    } while (result < 0 && errno == EINTR);
    if (result != 0)
    {
        throw error(errc::io, io_error("sync_file_range"));
    }
#else
    (void)fd;
    (void)offset;
    (void)bytes;
    (void)op;
    throw error(errc::unsupported, "kernel range writeback unavailable");
#endif
}
} // namespace

// One bounded queue per member. Only payload writes enter here. The worker
// never writes bytes or advances durability tickets. Hints that cannot fit
// are left to the normal barrier. A snapshot fence waits for submission,
// not media completion, and never waits for later generations indefinitely.
struct file_device::writeback_worker
{
    struct region
    {
        std::uint64_t offset, size;
    };

    using batch = std::array<region, 32>;
    file_device& file;
    std::function<void()> before_issue;
    mutable std::mutex mutex;
    std::condition_variable changed;
    batch pending{};
    std::size_t count = 0;
    std::uint64_t bytes = 0, accepted = 0, submitted = 0, required = 0;
    writeback_stats stats;
    bool stop = false;
    std::exception_ptr failure;
    std::thread thread;

    writeback_worker(file_device& owner, std::function<void()> hook)
        : file(owner)
        , before_issue(std::move(hook))
        , thread([this] { run(); })
    {
    }

    writeback_worker(const writeback_worker&) = delete;
    writeback_worker& operator=(const writeback_worker&) = delete;
    writeback_worker(writeback_worker&&) = delete;
    writeback_worker& operator=(writeback_worker&&) = delete;

    ~writeback_worker()
    {
        {
            const std::scoped_lock lock(mutex);
            stop = true;
        }
        changed.notify_all();
        thread.join();
    }

    void add(std::uint64_t offset, std::size_t size)
    {
        const std::scoped_lock lock(mutex);
        if (failure)
        {
            std::rethrow_exception(failure);
        }
        if (count && pending[count - 1].offset + pending[count - 1].size == offset
            && pending[count - 1].size + size <= 1_MiB)
        {
            pending[count - 1].size += size;
        }
        else if (count < pending.size())
        {
            pending[count++] = {offset, size};
        }
        else
        {
            ++stats.dropped;
            return;
        }
        ++accepted;
        bytes += size;
        if (count == 1 || bytes >= 256_KiB || count == pending.size())
        {
            changed.notify_all();
        }
    }

    void fence()
    {
        std::unique_lock lock(mutex);
        const auto target = accepted;
        if (submitted < target)
        {
            required = target;
            changed.notify_all();
            changed.wait(lock, [&] { return failure || submitted >= target; });
        }
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

    void run() noexcept
    {
        try
        {
            std::unique_lock lock(mutex);
            for (;;)
            {
                changed.wait(lock, [&] { return count || stop; });
                if (stop)
                {
                    return;
                }
                changed.wait_for(
                    lock,
                    std::chrono::milliseconds(1),
                    [&] { return stop || bytes >= 256_KiB || count == pending.size() || required > submitted; }
                );
                if (stop)
                {
                    return;
                }
                auto local = pending;
                auto n = std::exchange(count, 0);
                auto volume = std::exchange(bytes, 0);
                auto through = accepted;
                lock.unlock();
                auto start = writeback_clock::now();
                if (before_issue)
                {
                    before_issue();
                }
                for (const auto& range : std::span(local).first(n))
                {
                    page_io(file.fd_, range.offset, range.size, page_op::submit);
                }
                auto elapsed = duration_ns(start);
                lock.lock();
                stats.submit_ns += elapsed;
                stats.calls += n;
                stats.bytes += volume;
                submitted = through;
                changed.notify_all();
            }
        }
        catch (...)
        {
            file.flush_failed_.store(true);
            const std::scoped_lock lock(mutex);
            failure = std::current_exception();
            changed.notify_all();
        }
    }
};

void file_device::start_writeback(std::function<void()> before_issue)
{
    require(write_enabled(), errc::read_only, "writeback requires a writable file");
    require(!worker_, errc::invalid, "writeback already started");
    worker_ = std::make_unique<writeback_worker>(*this, std::move(before_issue));
}

void file_device::hint_writeback(std::uint64_t offset, std::size_t length)
{
    if (worker_ && length)
    {
        const auto position = begin_write(offset, length);
        worker_->add(position, length);
    }
}

file_device::writeback_stats file_device::writeback_counters() const
{
    if (!worker_)
    {
        return {};
    }
    const std::scoped_lock lock(worker_->mutex);
    return worker_->stats;
}

file_device::~file_device()
{
    worker_.reset();
    ::close(fd_);
}

file_device::file_device(int fd, std::string identity, std::uint64_t size, bool writable)
    : fd_(fd)
    , identity_(std::move(identity))
    , size_(size)
    , writable_(writable)
    , owner_pid_(::getpid())
{
}

std::uint32_t file_device::physical_block_size() const
{
    if (physical_)
    {
        return physical_;
    }
#ifdef __linux__
    struct stat st{};
    if (::fstat(fd_, &st) == 0 && S_ISREG(st.st_mode))
    {
        return backing_block_size(major(st.st_dev), minor(st.st_dev));
    }
#endif
    return 4096;
}

bool file_device::write_enabled() const
{
    return writable_ && owner_pid_ == ::getpid();
}

void file_device::check(std::uint64_t offset, std::size_t length) const
{
    require(
        length <= member_transfer && offset <= size_ && length <= size_ - offset
            && (alignment_ == 1 || (offset % alignment_ == 0 && length % alignment_ == 0)),
        errc::bounds,
        "file device range or transfer limit exceeded"
    );
}

bool file_device::is_zero(std::uint64_t offset, std::uint64_t length) const
{
    require(offset <= size_ && length <= size_ - offset, errc::bounds, "file zero check out of bounds");
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    if (physical_)
    {
        return storage_device::is_zero(offset, length);
    }
    // All file I/O uses explicit offsets. Never skip an allocated extent, even
    // for a partially sparse file. Unsupported queries fall back to reads.
    const auto end = data_offset + offset + length;
    auto pos = data_offset + offset;
    while (pos < end)
    {
        const auto data = ::lseek(fd_, static_cast<off_t>(pos), SEEK_DATA);
        if (data < 0)
        {
            if (errno == ENXIO)
            {
                struct stat st{};
                require(
                    ::fstat(fd_, &st) == 0 && std::cmp_greater_equal(st.st_size, end),
                    errc::io,
                    "short device file"
                );
                return true;
            }
            break;
        }
        const auto start = static_cast<std::uint64_t>(data);
        if (start >= end)
        {
            return true;
        }
        const auto hole = ::lseek(fd_, data, SEEK_HOLE);
        if (hole <= data || start < pos)
        {
            break;
        }
        pos = std::min(end, static_cast<std::uint64_t>(hole));
        if (!storage_device::is_zero(start - data_offset, pos - start))
        {
            return false;
        }
    }
    return pos == end || storage_device::is_zero(pos - data_offset, end - pos);
#else
    return storage_device::is_zero(offset, length);
#endif
}

byte_buffer file_device::read(std::uint64_t offset, std::size_t length) const
{
    check(offset, length);
    if (alignment_ > 1)
    {
        transfer buffer;
        const auto data = buffer.allocate(length);
        read_all(fd_, offset + data_offset, data);
        return {data.begin(), data.end()};
    }
    byte_buffer result(length);
    read_all(fd_, offset + data_offset, result);
    return result;
}

void file_device::write(std::uint64_t offset, std::span<const std::uint8_t> data)
{
    require(write_enabled(), errc::read_only, "device file is read-only or inherited across fork");
    check(offset, data.size());
    try
    {
        transfer buffer;
        write_all(fd_, offset + data_offset, buffer.prepare(alignment_, data));
    }
    catch (...)
    {
        // A partial transfer may have dirtied the file despite the error.
        end_write(offset, false);
        throw;
    }
    end_write(offset, true);
}

void file_device::write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    if (log_)
    {
        write_data_sync(offset, bytes);
    }
    else
    {
        write_durable(offset, bytes);
    }
}

void file_device::write_data_sync(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require(!flush_failed_, errc::io, "an earlier persistence operation failed");
    const auto pos = begin_write(offset, bytes.size());
#if defined(__linux__) && defined(RWF_DSYNC)
    transfer buffer;
    bytes = buffer.prepare(alignment_, bytes);
    iovec part{const_cast<std::uint8_t*>(bytes.data()), bytes.size()};
    ssize_t written = 0;
    do
    {
        written = ::pwritev2(fd_, &part, 1, static_cast<off_t>(pos), RWF_DSYNC);
    } while (written < 0 && errno == EINTR);
    if (written >= 0 && static_cast<std::size_t>(written) == bytes.size())
    {
        ++range_writes_;
        return;
    }
    // Only retry a rejected operation. A short write or media error
    // invalidates this handle even if a later fsync would succeed.
    if (written >= 0 || (errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL))
    {
        end_write(pos, false);
        throw error(errc::io, written < 0 ? io_error("pwritev2") : "short journal FUA write");
    }
#else
    (void)pos;
#endif
    write_durable(offset, bytes);
}

void file_device::flush_adjacent()
{
    flush_data(true, false, nullptr);
}

void file_device::flush()
{
    flush_data(false, false, nullptr);
}

void file_device::flush_data(bool merge, bool probe, flush_sample* sample)
{
    require(write_enabled(), errc::read_only, "device file is read-only or inherited across fork");
    auto start = sample ? writeback_clock::now() : writeback_clock::time_point{};
    if (sample)
    {
        *sample = {};
    }
    std::unique_lock lock(barrier_, std::defer_lock);
    if (merge)
    {
        lock.lock();
        if (sample)
        {
            sample->lock_ns = duration_ns(start);
        }
        if (flushed_since(dirty_mark_.load()))
        {
            ++merged_;
            if (sample)
            {
                sample->merged = true;
            }
            return;
        }
    }
    if (worker_)
    {
        if (sample)
        {
            start = writeback_clock::now();
        }
        worker_->fence();
        if (sample)
        {
            sample->worker_ns = duration_ns(start);
        }
    }
    const auto ticket = begin_flush();
    try
    {
        // Diagnostic mode moves Linux page writeback ahead of fsync.
        // Neither range submission nor either wait proves durability.
        if (probe && sample)
        {
            start = writeback_clock::now();
            page_io(fd_, 0, 0, page_op::prior);
            sample->prior_ns = duration_ns(start);
            start = writeback_clock::now();
            page_io(fd_, 0, 0, page_op::submit);
            sample->submit_ns = duration_ns(start);
            start = writeback_clock::now();
            page_io(fd_, 0, 0, page_op::wait);
            sample->wait_ns = duration_ns(start);
        }
        if (sample)
        {
            start = writeback_clock::now();
        }
        persist(fd_);
        if (sample)
        {
            sample->fsync_ns = duration_ns(start);
        }
        require(!flush_failed_.load(), errc::io, "concurrent persistence operation failed");
    }
    catch (...)
    {
        end_flush(ticket, false);
        throw;
    }
    end_flush(ticket, true);
}

std::uint64_t file_device::begin_read(std::uint64_t offset, std::size_t length) const
{
    check(offset, length);
    return offset + data_offset;
}

std::uint64_t file_device::begin_write(std::uint64_t offset, std::size_t length)
{
    require(write_enabled(), errc::read_only, "device file is read-only or inherited across fork");
    check(offset, length);
    return offset + data_offset;
}

std::uint64_t file_device::begin_flush()
{
    require(write_enabled(), errc::read_only, "device file is read-only or inherited across fork");
    // After a failed fsync the kernel may have dropped dirty pages; no later flush
    // can prove earlier writes durable, so the error sticks until reopen.
    require(!flush_failed_.load(), errc::io, "an earlier fsync failed; reopen the device file");
    return flushes_started_.fetch_add(1) + 1;
}

void file_device::end_flush(std::uint64_t token, bool ok) noexcept
{
    if (!ok)
    {
        flush_failed_.store(true);
        return;
    }
    flushes_completed_.fetch_add(1);
    auto newest = newest_completed_.load();
    while (newest < token && !newest_completed_.compare_exchange_weak(newest, token))
    {
    }
}
} // namespace tau::shora
