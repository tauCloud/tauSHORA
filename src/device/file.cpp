#include <tau/shora/device/file_device.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tau::shora {
namespace {
constexpr std::uint64_t max_size = 1ULL << 40;
struct OwnedFd {
    int fd = -1;
    ~OwnedFd() { if (fd >= 0) ::close(fd); }
    int release() { auto result = fd; fd = -1; return result; }
};
std::string io_error(const char* operation) { return std::string(operation) + ": " + std::strerror(errno); }
void read_all(int fd, std::uint64_t offset, std::span<std::uint8_t> buffer) {
    while (!buffer.empty()) {
        auto result = ::pread(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        if (result < 0 && errno == EINTR) continue;
        require(result > 0, Errc::io, result == 0 ? "unexpected end of device file" : io_error("pread"));
        offset += static_cast<std::size_t>(result); buffer = buffer.subspan(static_cast<std::size_t>(result));
    }
}
void write_all(int fd, std::uint64_t offset, std::span<const std::uint8_t> buffer) {
    while (!buffer.empty()) {
        auto result = ::pwrite(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        if (result < 0 && errno == EINTR) continue;
        require(result > 0, Errc::io, result == 0 ? "zero-length device write" : io_error("pwrite"));
        offset += static_cast<std::size_t>(result); buffer = buffer.subspan(static_cast<std::size_t>(result));
    }
}
void persist(int fd) {
    int result; do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    require(result == 0, Errc::io, io_error("fsync"));
}
void lock_file(int fd, bool writable) {
    require(::flock(fd, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0, Errc::resource, "device file is already in use");
    struct stat st{};
    require(::fstat(fd, &st) == 0 && S_ISREG(st.st_mode), Errc::invalid, "file adapter requires a regular file");
    require(st.st_nlink == 1, Errc::invalid, "hard-linked device files are not supported");
}
Bytes header(const std::string& id, std::uint64_t size) {
    Encoder e; e.string("tauSHORA-file-device"); e.u32(1); e.string(id); e.u64(size); e.u64(FileDevice::data_offset);
    auto bytes = frame(e.bytes); bytes.resize(FileDevice::header_size); return bytes;
}
std::optional<std::pair<std::string, std::uint64_t>> read_header(int fd, std::uint64_t offset) {
    try {
        Bytes bytes(FileDevice::header_size); read_all(fd, offset, bytes);
        auto payload = unframe(bytes); Decoder d{payload};
        require(d.string() == "tauSHORA-file-device" && d.u32() == 1, Errc::corrupt, "unknown file device format");
        auto id = d.string(); auto size = d.u64();
        require(id.size() == 36 && size >= 4096 && size <= max_size && d.u64() == FileDevice::data_offset,
                Errc::corrupt, "invalid file device header");
        d.end(); return std::make_pair(id, size);
    } catch (const Error&) { return {}; }
}
}
std::string random_uuid() {
    Bytes bytes(16); std::size_t done = 0;
    while (done < bytes.size()) {
        auto count = ::getrandom(bytes.data() + done, bytes.size() - done, 0);
        if (count < 0 && errno == EINTR) continue;
        require(count > 0, Errc::io, io_error("getrandom")); done += static_cast<std::size_t>(count);
    }
    bytes[6] = (bytes[6] & 0x0f) | 0x40; bytes[8] = (bytes[8] & 0x3f) | 0x80;
    const char* hex = "0123456789abcdef"; std::string id;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) id += '-';
        id += hex[bytes[i] >> 4]; id += hex[bytes[i] & 15];
    }
    return id;
}
std::shared_ptr<FileDevice> FileDevice::create(const std::string& path, std::uint64_t bytes) {
    require(bytes >= 4096 && bytes <= max_size, Errc::bounds, "invalid device file size");
    OwnedFd file{::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)};
    require(file.fd >= 0, Errc::io, io_error("create device file")); lock_file(file.fd, true);
    require(::ftruncate(file.fd, static_cast<off_t>(bytes + data_offset)) == 0, Errc::io, io_error("ftruncate"));
    auto id = random_uuid(); auto record = header(id, bytes);
    write_all(file.fd, 0, record); persist(file.fd);
    write_all(file.fd, header_size, record); persist(file.fd);
    auto parent = std::filesystem::path(path).parent_path();
    if (parent.empty()) parent = ".";
    OwnedFd directory{::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    require(directory.fd >= 0, Errc::io, io_error("open device directory")); persist(directory.fd);
    return std::shared_ptr<FileDevice>(new FileDevice(file.release(), id, bytes, true));
}
std::shared_ptr<FileDevice> FileDevice::open(const std::string& path, bool writable) {
    OwnedFd file{::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    require(file.fd >= 0, Errc::io, io_error("open device file")); lock_file(file.fd, writable);
    auto first = read_header(file.fd, 0), second = read_header(file.fd, header_size);
    require(first || second, Errc::corrupt, "both device bootstrap copies are invalid");
    require(!first || !second || first == second, Errc::corrupt, "conflicting device bootstrap copies");
    auto [id, bytes] = first ? *first : *second;
    struct stat st{}; require(::fstat(file.fd, &st) == 0 && st.st_size == static_cast<off_t>(bytes + data_offset),
                             Errc::corrupt, "device file length differs from bootstrap");
    return std::shared_ptr<FileDevice>(new FileDevice(file.release(), id, bytes, writable));
}
FileDevice::~FileDevice() { ::close(fd_); }
FileDevice::FileDevice(int fd, std::string identity, std::uint64_t size, bool writable)
    : fd_(fd), identity_(std::move(identity)), size_(size), writable_(writable), owner_pid_(::getpid()) {}
bool FileDevice::write_enabled() const { return writable_ && owner_pid_ == ::getpid(); }
void FileDevice::check(std::uint64_t offset, std::size_t length) const {
    require(offset <= size_ && length <= size_ - offset, Errc::bounds, "file device range out of bounds");
}
Bytes FileDevice::read(std::uint64_t offset, std::size_t length) const {
    check(offset, length); Bytes result(length); read_all(fd_, offset + data_offset, result); return result;
}
void FileDevice::write(std::uint64_t offset, std::span<const std::uint8_t> data) {
    require(write_enabled(), Errc::read_only, "device file is read-only or inherited across fork");
    check(offset, data.size()); write_all(fd_, offset + data_offset, data);
}
void FileDevice::flush() { require(write_enabled(), Errc::read_only, "device file is read-only or inherited across fork"); persist(fd_); }
}
