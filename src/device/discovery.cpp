#include <tau/shora/base/base.hpp>
#include <tau/shora/device/discovery.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include <fcntl.h>
#include <linux/blkzoned.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace tau::shora
{
namespace
{
std::string read_text(const std::filesystem::path& path)
{
    std::ifstream in(path);
    std::string value;
    std::getline(in, value);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\n'))
    {
        value.pop_back();
    }
    return value;
}

std::string nullable(const std::string& s)
{
    return s.empty() ? "null" : json_quote(s);
}

struct file_descriptor
{
    int value = -1;

    explicit file_descriptor(int value = -1)
        : value(value)
    {
    }

    file_descriptor(const file_descriptor&) = delete;
    file_descriptor& operator=(const file_descriptor&) = delete;

    ~file_descriptor()
    {
        if (value >= 0)
        {
            ::close(value);
        }
    }
};
} // namespace

std::uint32_t backing_block_size(std::uint32_t device_major, std::uint32_t device_minor, const std::string& sysfs)
{
    if (!device_major)
    {
        return 4096; // Anonymous filesystems have no backing queue.
    }
    const auto name = std::to_string(device_major) + ":" + std::to_string(device_minor);
    std::error_code ec;
    auto device = std::filesystem::canonical(std::filesystem::path(sysfs) / name, ec);
    if (ec)
    {
        return 4096;
    }
    if (std::filesystem::exists(device / "partition", ec))
    {
        device = device.parent_path();
    }
    // Stacked devices advertise their own effective physical unit.
    return !ec && read_text(device / "queue/physical_block_size") == "512" ? 512 : 4096;
}

std::string inventory_json(const std::string& sysfs)
{
    struct utsname u{};
    require(uname(&u) == 0, errc::io, "uname failed");
    std::ostringstream out;
    out << R"({"schema":1,"read_only":true,"kernel":)" << json_quote(u.release)
        << ",\"ublk_control_present\":" << (std::filesystem::exists("/dev/ublk-control") ? "true" : "false")
        << R"(,"ublk_features_negotiated":false,"devices":[)";
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : std::filesystem::directory_iterator(sysfs))
    {
        paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());
    bool first = true;
    for (const auto& path : paths)
    {
        if (!first)
        {
            out << ',';
        }
        first = false;
        out << "{\"name\":" << json_quote(path.filename().string());
        const std::vector<std::pair<std::string, std::string>> keys = {
            {"wwid", "wwid"},
            {"serial", "device/serial"},
            {"model", "device/model"},
            {"firmware", "device/rev"},
            {"size_512_sectors", "size"},
            {"logical_block_bytes", "queue/logical_block_size"},
            {"physical_block_bytes", "queue/physical_block_size"},
            {"zone_model", "queue/zoned"},
            {"zone_length_512_sectors", "queue/chunk_sectors"},
            {"nr_zones", "queue/nr_zones"},
            {"max_open_zones", "queue/max_open_zones"},
            {"max_active_zones", "queue/max_active_zones"},
            {"max_io_kib", "queue/max_sectors_kb"},
            {"partition", "partition"}
        };
        for (const auto& [key, file] : keys)
        {
            out << ',' << json_quote(key) << ':' << nullable(read_text(path / file));
        }
        out << '}';
    }
    out << "]}";
    return out.str();
}

std::string report_device_json(const std::string& path)
{
    file_descriptor fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    require(fd.value >= 0, errc::io, "read-only device open failed: " + std::string(std::strerror(errno)));
    struct stat st{};
    require(fstat(fd.value, &st) == 0 && S_ISBLK(st.st_mode), errc::invalid, "zone report requires a block device");
    std::uint64_t size = 0;
    int logical = 0;
    int physical = 0;
    require(
        ioctl(fd.value, BLKGETSIZE64, &size) == 0 && ioctl(fd.value, BLKSSZGET, &logical) == 0
            && ioctl(fd.value, BLKPBSZGET, &physical) == 0,
        errc::io,
        "block geometry query failed"
    );
    std::ostringstream out;
    out << "{\"path\":" << json_quote(path) << ",\"bytes\":" << size << ",\"logical_block_bytes\":" << logical
        << ",\"physical_block_bytes\":" << physical << ",\"zones\":[";
    constexpr std::size_t batch = 64;
    // max_align_t storage provides alignment for the kernel UAPI structure.
    std::vector<std::uint64_t> buffer((sizeof(blk_zone_report) + batch * sizeof(blk_zone) + 7) / 8);
    std::uint64_t sector = 0;
    bool first = true;
    while (sector < size / 512)
    {
        auto* report = reinterpret_cast<blk_zone_report*>(buffer.data());
        *report = {};
        report->sector = sector;
        report->nr_zones = batch;
        require(
            ioctl(fd.value, BLKREPORTZONE, report) == 0,
            errc::io,
            "BLKREPORTZONE failed: " + std::string(std::strerror(errno))
        );
        require(report->nr_zones > 0 && report->nr_zones <= batch, errc::io, "invalid zone report count");
        for (std::uint32_t i = 0; i < report->nr_zones; ++i)
        {
            const auto& z = report->zones[i];
            require(z.len && z.start == sector && z.len <= size / 512 - sector, errc::io, "invalid zone boundary");
            if (!first)
            {
                out << ',';
            }
            first = false;
            out << "{\"start_512_sectors\":" << z.start << ",\"length_512_sectors\":" << z.len
                << ",\"capacity_512_sectors\":";
            if (report->flags & BLK_ZONE_REP_CAPACITY)
            {
                out << z.capacity;
            }
            else
            {
                out << "null";
            }
            out << ",\"wp_512_sectors\":" << z.wp << ",\"type\":" << static_cast<unsigned>(z.type)
                << ",\"condition\":" << static_cast<unsigned>(z.cond) << '}';
            sector += z.len;
        }
    }
    out << "]}";
    return out.str();
}
} // namespace tau::shora
