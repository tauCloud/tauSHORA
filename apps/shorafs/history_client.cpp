#include <tau/shora/device/linux_zoned.hpp>
#include "history.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <iostream>

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace tau::shora::cli
{
namespace
{
using op = fs_history_control::operation;
using call = std::function<void(fs_history_control&)>;

void check(bool ok, const char* what)
{
    if (!ok)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }
}

struct descriptor
{
    int fd;

    explicit descriptor(int handle)
        : fd(handle)
    {
        check(fd >= 0, "open");
    }

    descriptor(const descriptor&) = delete;
    descriptor& operator=(const descriptor&) = delete;

    ~descriptor()
    {
        ::close(fd);
    }
};

std::uint64_t decimal(std::string_view text)
{
    std::uint64_t n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    require(ec == std::errc{} && end == text.data() + text.size(), errc::invalid, "expected unsigned decimal");
    return n;
}

void report(const call& send, fs_history_control m, std::ostream& output)
{
    send(m);
    const bool failure = m.failed;
    auto& stream = failure ? std::cerr : output;
    for (;;)
    {
        stream.write(m.data.data(), m.size);
        if (!m.token)
        {
            break;
        }
        m.action = op::next;
        send(m);
    }
    stream.flush();
    require(static_cast<bool>(stream), errc::io, "history output failed");
    require(!failure, errc::io, "incomplete version, nothing kept");
}

void read_version(const call& send, fs_history_control request, int fd)
{
    for (;;)
    {
        auto m = request;
        try
        {
            send(m);
        }
        catch (const error& e)
        {
            if (e.code == errc::io)
            {
                // Identify disjoint gaps only on a failed read.
                request.action = op::missing;
                report(send, request, std::cerr);
            }
            throw;
        }
        require(
            m.length <= request.length && m.size == std::min(m.length, m.data.size()),
            errc::io,
            "short historical read"
        );
        std::size_t sent = 0;
        while (sent < m.size)
        {
            const auto n = ::write(fd, m.data.data() + sent, m.size - sent);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            check(n > 0, "write historical data");
            sent += static_cast<std::size_t>(n);
        }
        request.length = m.length - m.size;
        if (!request.length)
        {
            return;
        }
        request.offset = checked_add(request.offset, m.size);
    }
}

void copy_out(const call& send, const fs_history_control& request, const std::filesystem::path& path)
{
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    const descriptor base(::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
    const auto temp = ".shora-history-" + random_uuid();
    const descriptor file(::openat(base.fd, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    try
    {
        read_version(send, request, file.fd);
        check(::fsync(file.fd) == 0, "sync copy");
        check(
            ::renameat2(base.fd, temp.c_str(), base.fd, path.filename().c_str(), RENAME_NOREPLACE) == 0,
            "publish new file"
        );
    }
    catch (...)
    {
        ::unlinkat(base.fd, temp.c_str(), 0);
        throw;
    }
    check(::fsync(base.fd) == 0, "copy published but directory sync failed");
}
} // namespace

int history_client(int argc, char** argv)
{
    if (geteuid() != 0)
    {
        throw std::system_error(EPERM, std::generic_category(), "history requires UID 0");
    }
    constexpr auto usage =
        "usage: shorafs history ACTION MOUNT [ARGS] or shorafs history ACTION --offline ID [ARGS] MEMBERS... "
        "where ACTION is points, point, keeps, release KEEP_ID, keep POINT|now /PATH, "
        "list|stat|missing VERSION /PATH, read VERSION /PATH OFFSET LENGTH or copy VERSION /PATH NEW_FILE. "
        "VERSION is POINT or keep:KEEP_ID";
    require(argc >= 4, errc::invalid, usage);
    const std::string_view action(argv[2]);
    const std::map<std::string_view, op> actions{
        {"points", op::points},
        {"point", op::point},
        {"list", op::list},
        {"stat", op::stat},
        {"read", op::read},
        {"copy", op::read},
        {"missing", op::missing},
        {"keep", op::keep},
        {"keeps", op::keeps},
        {"release", op::release}
    };
    require(actions.contains(action), errc::invalid, usage);
    fs_history_control m;
    m.action = actions.at(action);
    const bool offline = std::string_view(argv[3]) == "--offline";
    int next = offline ? 5 : 4;
    auto argument = [&]() -> std::string_view
    {
        require(next < argc, errc::invalid, usage);
        return argv[next++];
    };
    if (m.action != op::points && m.action != op::keeps && m.action != op::point)
    {
        auto id = argument();
        if (id.starts_with("keep:"))
        {
            require(!changes_history(m.action), errc::invalid, usage);
            id.remove_prefix(5);
            m.kept = 1;
        }
        if (m.action != op::keep || id != "now")
        {
            m.id = decimal(id);
            require(m.id, errc::invalid, "expected a positive history ID");
        }
        if (m.action != op::release)
        {
            const auto path = argument();
            require(path.starts_with('/') && path.size() <= m.data.size(), errc::invalid, usage);
            m.size = static_cast<std::uint32_t>(path.size());
            std::ranges::copy(path, m.data.begin());
        }
    }
    std::string_view destination;
    if (action == "copy")
    {
        m.length = UINT64_MAX;
        destination = argument();
        require(!destination.empty(), errc::invalid, usage);
    }
    else if (action == "read")
    {
        m.offset = decimal(argument());
        m.length = decimal(argument());
        require(m.length != UINT64_MAX, errc::invalid, "reserved length");
    }
    const auto run = [&](const call& send)
    {
        if (!destination.empty())
        {
            copy_out(send, m, destination);
        }
        else if (m.action == op::read)
        {
            read_version(send, m, STDOUT_FILENO);
        }
        else
        {
            report(send, m, std::cout);
        }
    };
    if (offline)
    {
        require(next < argc, errc::invalid, usage);
        require(!changes_history(m.action), errc::read_only, "offline history is read-only");
        const std::vector<std::string> paths(argv + next, argv + argc);
        auto members = open_zoned_members(paths, false);
        stripe_array array(checkpoint_store::assemble(members.metadata, false), members.data);
        shora_fs fs(array, argv[4], shora_fs::mode::check);
        history_control control;
        run([&](auto& msg) { control.execute(fs, nullptr, msg); });
    }
    else
    {
        require(next == argc, errc::invalid, usage);
        const descriptor mount(::open(argv[3], O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        struct statfs info{};
        check(::fstatfs(mount.fd, &info) == 0, "stat mount");
        require(info.f_type == FUSE_SUPER_MAGIC, errc::invalid, "expected the shoraFS mount root");
        run(
            [&](auto& msg)
            {
                const auto rc = ::ioctl(mount.fd, fs_history_ioctl, &msg);
                if (rc < 0 && errno == EIO && msg.action == op::read)
                {
                    throw error(errc::io, "cannot read historical data");
                }
                check(rc >= 0, "shoraFS history ioctl");
                require(!rc && msg.size <= msg.data.size(), errc::io, "invalid history reply");
            }
        );
    }
    return 0;
}
} // namespace tau::shora::cli
