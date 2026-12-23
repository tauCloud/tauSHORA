#include <tau/shora/device/file_device.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

namespace tau::shora
{
namespace
{
constexpr std::uint64_t max_size = 1ULL << 40;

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

void lock_file(int fd, bool writable)
{
    require(
        ::flock(fd, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0,
        errc::resource,
        "device file is already in use"
    );
    struct stat st{};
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

file_device::~file_device()
{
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

bool file_device::write_enabled() const
{
    return writable_ && owner_pid_ == ::getpid();
}

void file_device::check(std::uint64_t offset, std::size_t length) const
{
    require(offset <= size_ && length <= size_ - offset, errc::bounds, "file device range out of bounds");
}

byte_buffer file_device::read(std::uint64_t offset, std::size_t length) const
{
    check(offset, length);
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
        write_all(fd_, offset + data_offset, data);
    }
    catch (...)
    {
        // A partial transfer may have dirtied the file despite the error.
        end_write(offset, false);
        throw;
    }
    end_write(offset, true);
}

void file_device::write_data_sync(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require(!flush_failed_, errc::io, "an earlier persistence operation failed");
    const auto pos = begin_write(offset, bytes.size());
#if defined(__linux__) && defined(RWF_DSYNC)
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
    require(write_enabled(), errc::read_only, "device file is read-only or inherited across fork");
    // Only adjacent callers serialize here. Writes need no lock. A waiter
    // rechecks the latest completed write after the leader returns. On a
    // failed barrier flushed_since stays false and begin_flush fails closed.
    const std::scoped_lock lock(barrier_);
    if (flushed_since(dirty_mark_.load()))
    {
        ++merged_;
        return;
    }
    flush();
}

void file_device::flush()
{
    const auto ticket = begin_flush();
    try
    {
        persist(fd_);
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
