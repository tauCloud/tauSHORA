#include "history.hpp"

#include "admin.hpp"

#include <algorithm>
#include <sstream>

namespace tau::shora::cli
{
namespace
{
using op = fs_history_control::operation;

std::string hex(std::string_view bytes)
{
    constexpr auto digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (unsigned char c : bytes)
    {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

void entry(std::ostream& out, const shora_fs::file& f)
{
    const auto& a = f.attrs;
    out << R"({"ino":)" << f.ino << R"(,"parent":)" << f.parent << R"(,"name_hex":")" << hex(f.name)
        << R"(","directory":)" << f.directory << R"(,"size":)" << f.size << R"(,"allocated":)" << f.allocated
        << R"(,"uid":)" << a.uid << R"(,"gid":)" << a.gid << R"(,"mode":)" << a.mode << R"(,"atime_ns":)" << a.atime_ns
        << R"(,"mtime_ns":)" << a.mtime_ns << R"(,"ctime_ns":)" << a.ctime_ns << "}\n";
}

void gaps(std::ostream& out, std::string_view path, std::uint64_t ino, const std::vector<shora_fs::history_gap>& lost)
{
    using cause = shora_fs::history_gap::cause;
    for (const auto& gap : lost)
    {
        const auto* why = gap.reason == cause::reset      ? "zone reset"
                          : gap.reason == cause::checksum ? "checksum mismatch"
                                                          : "unreadable data";
        out << R"({"ino":)" << ino << R"(,"path_hex":")" << hex(path) << R"(","first":)" << gap.first << R"(,"end":)"
            << gap.end << R"(,"reason":"lost bytes [)" << gap.first << ", " << gap.end << ") after " << why << "\"}\n";
    }
}

void point(std::ostream& out, const shora_fs::history_point& p)
{
    out << R"({"id":)" << p.id << R"(,"time_ns":)" << p.time_ns << "}\n";
}

void descriptor(std::ostream& out, const shora_fs& fs, const shora_fs::history_keep& k)
{
    out << R"({"id":)" << k.id << R"(,"point":)" << k.point << R"(,"time_ns":)" << k.time_ns << R"(,"ino":)" << k.ino
        << R"(,"path_hex":")" << hex(fs.keep_path(k.id)) << R"(","directory":)" << k.directory << "}\n";
}

std::uint64_t live_inode(const shora_fs& fs, std::string_view path)
{
    require(path.starts_with('/'), errc::invalid, "expected absolute path");
    auto ino = shora_fs::root;
    while (path.size() > 1)
    {
        path.remove_prefix(1);
        const auto name = path.substr(0, path.find('/'));
        const auto f = require_value(fs.lookup(std::string(name), ino), errc::invalid, "missing keep target");
        ino = f.ino;
        path.remove_prefix(name.size());
        require(path.empty() || f.directory, errc::invalid, "not a directory");
    }
    return ino;
}

void query(shora_fs& fs, fs_admin* admin, fs_history_control& m, std::ostream& out)
{
    fs.history_policy();
    require(m.size <= m.data.size() && m.kept <= 1, errc::invalid, "invalid history request");
    const std::string_view path(m.data.data(), m.size);
    if (changes_history(m.action))
    {
        require(admin && fs.writable(), errc::read_only, "history changes require a writable mount");
        require(!m.kept, errc::read_only, "kept versions are read-only");
    }
    switch (m.action)
    {
        case op::points:
            for (const auto& p : fs.list_points())
            {
                point(out, p);
            }
            return;
        case op::point:
            point(out, admin->sample());
            return;
        case op::keeps:
            for (const auto& k : fs.list_keeps())
            {
                descriptor(out, fs, k);
            }
            return;
        case op::release:
            fs.release(m.id);
            out << R"({"released":)" << m.id << "}\n";
            return;
        case op::keep:
        {
            const auto ino =
                m.id ? require_value(fs.open_point(m.id).lookup(path), errc::invalid, "missing keep target").ino
                     : live_inode(fs, path);
            const auto result = fs.keep(m.id, ino);
            if (result.kept)
            {
                descriptor(out, fs, *result.kept);
            }
            else
            {
                m.failed = 1;
                for (const auto& f : result.missing)
                {
                    gaps(out, f.path, f.ino, f.gaps);
                }
            }
            return;
        }
        case op::list:
        case op::stat:
        case op::missing:
        case op::read:
            break;
        default:
            throw error(errc::invalid, "unknown history action");
    }
    const auto view = m.kept ? fs.open_keep(m.id) : fs.open_point(m.id);
    const auto f = require_value(view.lookup(path), errc::invalid, "missing historical path");
    if (m.action == op::list)
    {
        for (const auto& child : view.list(f.ino))
        {
            entry(out, child);
        }
    }
    else if (m.action == op::stat)
    {
        entry(out, f);
    }
    else if (m.action == op::missing)
    {
        const auto missing = view.missing(f.ino);
        if (missing.empty())
        {
            out << "{\"complete\":true}\n";
        }
        gaps(out, path, f.ino, missing);
    }
    else
    {
        require(!f.directory && m.offset <= f.size, errc::invalid, "expected a file and valid offset");
        if (m.length == UINT64_MAX)
        {
            m.length = f.size - m.offset;
        }
        require(m.length <= f.size - m.offset, errc::bounds, "range exceeds historical file");
        const auto data = view.read(f.ino, m.offset, std::min<std::uint64_t>(m.length, m.data.size()));
        m.size = static_cast<std::uint32_t>(data.size());
        std::ranges::copy(data, m.data.begin());
    }
}
} // namespace

bool changes_history(fs_history_control::operation action)
{
    return action == op::point || action == op::keep || action == op::release;
}

void history_control::execute(shora_fs& fs, fs_admin* admin, fs_history_control& m)
{
    m.failed = 0;
    if (m.action == op::next)
    {
        require(m.token && m.token == token_ && sent_ < report_.size(), errc::unavailable, "expired history report");
    }
    else
    {
        m.token = 0;
        std::ostringstream out;
        out << std::boolalpha;
        query(fs, admin, m, out);
        if (m.action == op::read)
        {
            return;
        }
        require(static_cast<bool>(out), errc::resource, "history report failed");
        const auto bytes = out.view();
        if (bytes.size() <= m.data.size())
        {
            m.size = static_cast<std::uint32_t>(bytes.size());
            std::ranges::copy(bytes, m.data.begin());
            return;
        }
        report_ = std::move(out).str();
        sent_ = 0;
    }
    m.size = static_cast<std::uint32_t>(report_.copy(m.data.data(), m.data.size(), sent_));
    sent_ += m.size;
    m.token = sent_ < report_.size() ? ++token_ : 0;
    if (!m.token)
    {
        report_ = {};
    }
}
} // namespace tau::shora::cli
