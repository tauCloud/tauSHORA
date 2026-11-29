#include <tau/shora/control/control.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <utility>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace tau::shora
{
namespace
{
using monotonic_clock = std::chrono::steady_clock;

struct socket_handle
{
    int fd = -1;

    explicit socket_handle(int n = -1)
        : fd(n)
    {
    }

    ~socket_handle()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }

    socket_handle(const socket_handle&) = delete;
    socket_handle& operator=(const socket_handle&) = delete;

    socket_handle(socket_handle&& other) noexcept
        : fd(other.fd)
    {
        other.fd = -1;
    }

    socket_handle& operator=(socket_handle&& other) noexcept
    {
        if (this != &other)
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
};

sockaddr_un address(const std::string& path)
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    require(
        !path.empty() && path.front() == '/' && path.size() < sizeof(addr.sun_path)
            && path.find('\0') == std::string::npos,
        errc::invalid,
        "control socket requires a short absolute path"
    );
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return addr;
}

byte_buffer request_bytes(const std::vector<std::string>& arguments)
{
    require(
        !arguments.empty() && arguments.size() <= control_server::max_arguments,
        errc::bounds,
        "invalid control argument count"
    );
    encoder e;
    e.string("tauSHORA-control");
    e.u32(1);
    e.u32(static_cast<std::uint32_t>(arguments.size()));
    for (const auto& arg : arguments)
    {
        require(arg.size() <= 4096 && arg.find('\0') == std::string::npos, errc::bounds, "invalid control argument");
        e.string(arg);
    }
    auto result = frame(e.bytes);
    require(result.size() <= control_server::max_packet, errc::bounds, "control request is too large");
    return result;
}

std::vector<std::string> request_arguments(std::span<const std::uint8_t> bytes)
{
    auto payload = unframe(bytes);
    decoder d{payload};
    require(d.string() == "tauSHORA-control" && d.u32() == 1, errc::unsupported, "unsupported control protocol");
    auto count = d.u32();
    require(count && count <= control_server::max_arguments, errc::bounds, "invalid control argument count");
    std::vector<std::string> arguments;
    for (unsigned i = 0; i < count; ++i)
    {
        auto bytes = d.blob(4096);
        std::string arg(bytes.begin(), bytes.end());
        require(arg.find('\0') == std::string::npos, errc::bounds, "invalid control argument");
        arguments.push_back(std::move(arg));
    }
    d.end();
    return arguments;
}

byte_buffer response(std::uint32_t code, const std::string& message)
{
    require(message.size() <= control_server::max_packet - 128, errc::bounds, "control response is too large");
    encoder e;
    e.string("tauSHORA-control-reply");
    e.u32(1);
    e.u32(code);
    e.string(message);
    return frame(e.bytes);
}

byte_buffer failure(errc code, const char* message)
{
    return response(
        static_cast<std::uint32_t>(code) + 1,
        std::string(message).substr(0, control_server::max_packet - 128)
    );
}

bool same_peer(int fd)
{
    ucred credentials{};
    socklen_t length = sizeof(credentials);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0 && length == sizeof(credentials)
           && credentials.uid == geteuid();
}

void ready(int fd, short events, monotonic_clock::time_point deadline)
{
    for (;;)
    {
        auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - monotonic_clock::now()).count();
        require(remaining > 0, errc::io, "control deadline expired; mutation outcome may be unknown");
        pollfd p{fd, events, 0};
        auto result = ::poll(&p, 1, static_cast<int>(remaining));
        if (result < 0 && errno == EINTR)
        {
            continue;
        }
        require(
            result > 0 && !(p.revents & (POLLERR | POLLNVAL)),
            errc::io,
            "control connection failed or timed out; inspect durable status"
        );
        require(p.revents & events, errc::io, "control peer disconnected; mutation outcome may be unknown");
        return;
    }
}
} // namespace

struct control_server::state_data
{
    socket_handle listener;

    struct control_client
    {
        socket_handle socket;
        monotonic_clock::time_point expires;
    };

    std::vector<control_client> clients;
    std::string path;
    command_handler handler;
    dev_t device = 0;
    ino_t inode = 0;
    pid_t owner = getpid();

    ~state_data()
    {
        struct stat info{};
        if (owner == getpid() && inode && lstat(path.c_str(), &info) == 0 && info.st_dev == device
            && info.st_ino == inode && S_ISSOCK(info.st_mode))
        {
            unlink(path.c_str());
        }
    }
};

control_server::control_server(const std::string& path, command_handler handler)
    : state_(std::make_unique<state_data>())
{
    auto addr = address(path);
    require(static_cast<bool>(handler), errc::invalid, "control handler is missing");
    auto parent = std::filesystem::path(path).parent_path();
    struct stat info{};
    require(
        lstat(parent.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == geteuid()
            && !(info.st_mode & 0077),
        errc::invalid,
        "control socket parent must be an owned private directory (0700)"
    );
    state_->path = path;
    state_->handler = std::move(handler);
    state_->clients.reserve(16);
    state_->listener = socket_handle(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    require(state_->listener.fd >= 0, errc::io, "cannot create control socket");
    require(
        bind(state_->listener.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
        errc::resource,
        "control socket path is already present or unavailable"
    );
    require(
        lstat(path.c_str(), &info) == 0 && S_ISSOCK(info.st_mode),
        errc::io,
        "cannot identify created control socket"
    );
    state_->device = info.st_dev;
    state_->inode = info.st_ino;
    require(
        chmod(path.c_str(), 0600) == 0 && listen(state_->listener.fd, 16) == 0,
        errc::io,
        "cannot start private control listener"
    );
}

control_server::~control_server() = default;

void control_server::poll()
{
    require(state_->owner == getpid(), errc::read_only, "forked process cannot operate control listener");
    for (unsigned accepted = 0; accepted < 4 && state_->clients.size() < 16; ++accepted)
    {
        socket_handle client(accept4(state_->listener.fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (client.fd < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            {
                break;
            }
            throw error(errc::io, "control accept failed");
        }
        if (same_peer(client.fd))
        {
            state_->clients.push_back({std::move(client), monotonic_clock::now() + std::chrono::seconds(5)});
        }
    }
    unsigned dispatched = 0;
    for (auto it = state_->clients.begin(); it != state_->clients.end() && dispatched < 4;)
    {
        std::array<std::uint8_t, max_packet> buffer{};
        auto count = recv(it->socket.fd, buffer.data(), buffer.size(), MSG_DONTWAIT | MSG_TRUNC);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            && monotonic_clock::now() < it->expires)
        {
            ++it;
            continue;
        }
        if (count > 0)
        {
            byte_buffer reply;
            try
            {
                require(std::cmp_less_equal(count, buffer.size()), errc::bounds, "control request is too large");
                auto args = request_arguments(std::span(buffer).first(static_cast<std::size_t>(count)));
                reply = response(0, state_->handler(args));
            }
            catch (const error& error)
            {
                reply = failure(error.code, error.what());
            }
            catch (const std::exception& error)
            {
                reply = failure(errc::io, error.what());
            }
            (void)send(it->socket.fd, reply.data(), reply.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            ++dispatched;
        }
        it = state_->clients.erase(it);
    }
}

std::string control_request(const std::string& path, const std::vector<std::string>& arguments, unsigned timeout_ms)
{
    auto addr = address(path);
    auto bytes = request_bytes(arguments);
    require(timeout_ms && timeout_ms <= 300000, errc::bounds, "invalid control timeout");
    socket_handle peer(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    require(peer.fd >= 0, errc::io, "cannot create control client");
    auto deadline = monotonic_clock::now() + std::chrono::milliseconds(timeout_ms);
    require(
        connect(peer.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
        errc::io,
        "cannot connect to control socket"
    );
    require(same_peer(peer.fd), errc::read_only, "control server belongs to another user");
    ready(peer.fd, POLLOUT, deadline);
    auto sent = send(peer.fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    require(std::cmp_equal(sent, bytes.size()), errc::io, "control request was not sent completely");
    ready(peer.fd, POLLIN, deadline);
    std::array<std::uint8_t, control_server::max_packet> buffer{};
    auto count = recv(peer.fd, buffer.data(), buffer.size(), MSG_TRUNC);
    require(
        count > 0 && std::cmp_less_equal(count, buffer.size()),
        errc::io,
        "invalid control reply; mutation outcome may be unknown"
    );
    auto payload = unframe(std::span(buffer).first(static_cast<std::size_t>(count)));
    decoder d{payload};
    require(d.string() == "tauSHORA-control-reply" && d.u32() == 1, errc::unsupported, "unsupported control reply");
    auto code = d.u32();
    auto body = d.blob(control_server::max_packet);
    d.end();
    std::string result(body.begin(), body.end());
    require(code <= static_cast<std::uint32_t>(errc::io) + 1, errc::corrupt, "invalid control error code");
    if (code)
    {
        throw error(static_cast<errc>(code - 1), result);
    }
    return result;
}
} // namespace tau::shora
