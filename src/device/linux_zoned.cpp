#include <tau/shora/device/linux_zoned.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <utility>

#include <fcntl.h>
#include <linux/blkzoned.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <unistd.h>

namespace tau::shora
{
namespace
{
constexpr std::uint64_t page = 4096, labels_size = 2 * page;
constexpr std::uint32_t max_zones = 65536;

std::string failure(const char* operation)
{
    return std::string(operation) + ": " + std::strerror(errno);
}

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
        auto n = fd;
        fd = -1;
        return n;
    }
};

struct aligned_buffer
{
    void* pointer = nullptr;

    explicit aligned_buffer(std::size_t size)
    {
        require(posix_memalign(&pointer, page, size) == 0, errc::no_space, "aligned I/O allocation failed");
    }

    ~aligned_buffer()
    {
        std::free(pointer);
    }

    aligned_buffer(const aligned_buffer&) = delete;
    aligned_buffer& operator=(const aligned_buffer&) = delete;
};

std::string text(const std::filesystem::path& path)
{
    std::ifstream in(path);
    std::string value;
    std::getline(in, value);
    return value;
}

std::uint32_t limit(const std::filesystem::path& path)
{
    auto s = text(path);
    std::uint32_t n = 0;
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
    require(
        error == std::errc{} && end == s.data() + s.size() && !s.empty(),
        errc::unsupported,
        "missing or invalid Linux zone resource limit"
    );
    return n;
}

void bounds(std::uint64_t offset, std::size_t count, std::uint64_t size, std::size_t transfer_limit = member_transfer)
{
    require(
        offset <= size && count <= size - offset && count <= transfer_limit,
        errc::bounds,
        "Linux device range or transfer limit exceeded"
    );
}

void direct_read(int fd, std::uint64_t offset, void* buffer, std::size_t length, member_io_view view)
{
    member_io_timer timer(view.timing);
    ssize_t n;
    do
    {
        n = ::pread(fd, buffer, length, static_cast<off_t>(offset));
    } while (n < 0 && errno == EINTR);
    timer.finish(view.read(), length, n);
    require(std::cmp_equal(n, length), errc::io, n < 0 ? failure("direct pread") : "short direct read");
}

byte_buffer read_bytes(int fd, std::uint64_t offset, std::size_t count, std::uint32_t sector, member_io_view view = {})
{
    if (!count)
    {
        return {};
    }
    auto begin = offset / sector * sector;
    auto end = checked_add(offset, count);
    end = checked_add(end, sector - 1) / sector * sector;
    auto length = static_cast<std::size_t>(end - begin);
    aligned_buffer buffer(length);
    direct_read(fd, begin, buffer.pointer, length, view);
    auto* p = static_cast<std::uint8_t*>(buffer.pointer) + offset - begin;
    return {p, p + count};
}

void persist(int fd, member_io_timing* timing = nullptr);

void write_bytes(
    int fd,
    std::uint64_t offset,
    std::span<const std::uint8_t> bytes,
    std::uint32_t sector,
    bool durable = false,
    member_io_view view = {}
)
{
    if (bytes.empty())
    {
        return;
    }
    auto begin = offset / sector * sector;
    auto end = checked_add(offset, bytes.size());
    end = checked_add(end, sector - 1) / sector * sector;
    auto length = static_cast<std::size_t>(end - begin);
    aligned_buffer buffer(length);
    if (begin != offset || length != bytes.size())
    {
        auto old = read_bytes(fd, begin, length, sector, view);
        std::memcpy(buffer.pointer, old.data(), length);
    }
    std::memcpy(static_cast<std::uint8_t*>(buffer.pointer) + offset - begin, bytes.data(), bytes.size());
    // Never retry a possibly submitted sequential write. Recovery must observe
    // the actual device pointer after any short or failed write.
    if (durable)
    {
        iovec vec{buffer.pointer, length};
        member_io_timer timer(view.timing);
        const auto n = ::pwritev2(fd, &vec, 1, static_cast<off_t>(begin), RWF_DSYNC);
        timer.finish(view.write(true), length, n);
        if (std::cmp_equal(n, length))
        {
            return;
        }
        require(
            n < 0 && (errno == EOPNOTSUPP || errno == ENOSYS),
            errc::io,
            n < 0 ? failure("durable direct write") : "short durable direct write"
        );
    }
    member_io_timer timer(view.timing);
    auto n = ::pwrite(fd, buffer.pointer, length, static_cast<off_t>(begin));
    timer.finish(view.write(false), length, n);
    require(std::cmp_equal(n, length), errc::io, n < 0 ? failure("direct pwrite") : "short direct write");
    if (durable)
    {
        persist(fd, view.timing);
    }
}

void persist(int fd, member_io_timing* timing)
{
    member_io_timer timer(timing);
    int n;
    do
    {
        n = ::fsync(fd);
    } while (n < 0 && errno == EINTR);
    timer.finish(member_io_op::flush, 0, n);
    require(n == 0, errc::io, failure("block-device fsync"));
}

std::vector<blk_zone> report(int fd, std::uint64_t sector, std::uint32_t count, member_io_timing* timing = nullptr)
{
    require(count && count <= 64, errc::bounds, "invalid Linux report batch");
    std::vector<std::uint64_t> bytes((sizeof(blk_zone_report) + count * sizeof(blk_zone) + 7) / 8);
    auto* r = reinterpret_cast<blk_zone_report*>(bytes.data());
    r->sector = sector;
    r->nr_zones = count;
    member_io_timer timer(timing);
    int n;
    do
    {
        n = ioctl(fd, BLKREPORTZONE, r);
    } while (n < 0 && errno == EINTR);
    timer.finish(member_io_op::zone_report, 0, n);
    require(n == 0, errc::io, failure("BLKREPORTZONE"));
    require(
        r->nr_zones && r->nr_zones <= count && (r->flags & BLK_ZONE_REP_CAPACITY),
        errc::unsupported,
        "zone count/capacity report unavailable"
    );
    return {r->zones, r->zones + r->nr_zones};
}

struct linux_layout
{
    physical_geometry geometry;
    std::uint64_t device_bytes = 0, conventional_bytes = 0;
    std::uint32_t zones = 0, physical_sector = 0;
    std::string hardware_id;
};

linux_layout discover(int fd, dev_t device)
{
    linux_layout result;
    int logical = 0;
    int physical = 0;
    require(
        ioctl(fd, BLKGETSIZE64, &result.device_bytes) == 0 && ioctl(fd, BLKSSZGET, &logical) == 0
            && ioctl(fd, BLKPBSZGET, &physical) == 0,
        errc::io,
        "Linux block geometry query failed"
    );
    require(
        (logical == 512 || logical == 4096) && physical >= logical && physical <= 4096
            && std::has_single_bit(static_cast<unsigned>(physical)) && result.device_bytes <= INT64_MAX
            && result.device_bytes % logical == 0,
        errc::unsupported,
        "unsupported Linux sector/device geometry"
    );
    result.geometry.block_size = logical;
    result.physical_sector = physical;
    auto sys =
        std::filesystem::path("/sys/dev/block") / (std::to_string(major(device)) + ":" + std::to_string(minor(device)));
    require(
        !std::filesystem::exists(sys / "partition") && text(sys / "queue/zoned") == "host-managed",
        errc::unsupported,
        "requires a whole host-managed block device"
    );
    result.geometry.max_open = limit(sys / "queue/max_open_zones");
    result.geometry.max_active = limit(sys / "queue/max_active_zones");
    result.hardware_id = text(sys / "wwid");
    if (result.hardware_id.empty())
    {
        result.hardware_id = text(sys / "device/wwid");
    }
    require(result.hardware_id.size() <= 256, errc::unsupported, "Linux device identifier too long");
    std::uint64_t position = 0;
    bool sequential = false;
    std::uint32_t total = 0;
    while (position < result.device_bytes / 512)
    {
        for (const auto& z : report(fd, position, 64))
        {
            require(
                ++total <= max_zones && z.start == position && z.len && z.len <= result.device_bytes / 512 - position
                    && z.capacity && z.capacity <= z.len && z.start % (logical / 512) == 0
                    && z.len % (logical / 512) == 0 && z.capacity % (logical / 512) == 0,
                errc::unsupported,
                "invalid or excessive physical zone geometry"
            );
            position += z.len;
            if (z.type == BLK_ZONE_TYPE_CONVENTIONAL)
            {
                require(
                    !sequential && z.capacity == z.len,
                    errc::unsupported,
                    "conventional zones must form a fully writable prefix"
                );
                result.conventional_bytes = position * 512;
            }
            else
            {
                require(z.type == BLK_ZONE_TYPE_SEQWRITE_REQ, errc::unsupported, "unsupported physical zone type");
                if (!sequential)
                {
                    result.geometry.zone_blocks = z.len / (logical / 512);
                    result.geometry.capacity_blocks = z.capacity / (logical / 512);
                    sequential = true;
                }
                auto length = result.geometry.zone_blocks * (logical / 512);
                if (z.len < length && position == result.device_bytes / 512)
                {
                    continue; // Unusable final fragment.
                }
                require(
                    z.len == length && z.capacity == result.geometry.capacity_blocks * (logical / 512),
                    errc::unsupported,
                    "nonuniform sequential zone geometry"
                );
                ++result.zones;
            }
        }
    }
    require(
        result.zones && result.conventional_bytes >= labels_size + checkpoint_reservation_bytes,
        errc::unsupported,
        "insufficient conventional prefix or sequential zones"
    );
    result.geometry.validate();
    return result;
}

byte_buffer label(const linux_layout& l, const std::string& id)
{
    encoder e;
    e.string("tauSHORA-linux-zoned");
    e.u32(1);
    e.string(id);
    e.string(l.hardware_id);
    e.u64(l.device_bytes);
    e.u64(l.conventional_bytes);
    e.u32(l.geometry.block_size);
    e.u32(l.physical_sector);
    e.u64(l.geometry.zone_blocks);
    e.u64(l.geometry.capacity_blocks);
    e.u32(l.zones);
    // Resource limits are negotiated from the current kernel, not disk authority.
    auto bytes = frame(e.bytes);
    require(bytes.size() <= page, errc::bounds, "Linux bootstrap exceeds page");
    bytes.resize(page);
    return bytes;
}
} // namespace

struct linux_zoned_device::state_data
{
    int fd = -1, owner = 0;
    bool writable = false, poisoned = false;
    std::string id;
    linux_layout layout;
    mutable std::mutex mutex;
    mutable member_io_timing timing;
    // Only the exclusive writer may reuse this inventory. Reopen starts cold.
    std::map<std::uint32_t, physical_zone> nonempty;
    bool inventory_valid = false;

    // A band's submitted write pointer and how many accepted writes on it have not ended.
    struct band_pointer
    {
        physical_zone zone;
        std::uint32_t in_flight = 0;
    };

    // Trusted submitted pointers by band; a band without an entry is reported before its next write.
    std::map<std::uint32_t, band_pointer> submitted;

    ~state_data()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }

    static std::shared_ptr<state_data> attach(const std::string& path, bool writable)
    {
        owned_fd handle{
            ::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_EXCL | O_DIRECT | O_CLOEXEC | O_NONBLOCK)
        };
        require(handle.fd >= 0, errno == EBUSY ? errc::resource : errc::io, failure("exclusive block-device open"));
        struct stat st{};
        require(
            fstat(handle.fd, &st) == 0 && S_ISBLK(st.st_mode),
            errc::invalid,
            "Linux adapter requires a block device"
        );
        // Opened nonblocking for open() alone; io_uring must not report EAGAIN for a busy device queue.
        require(
            fcntl(handle.fd, F_SETFL, fcntl(handle.fd, F_GETFL) & ~O_NONBLOCK) == 0,
            errc::io,
            failure("clear O_NONBLOCK")
        );
        require(
            flock(handle.fd, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0,
            errc::resource,
            "Linux device already in use"
        );
        auto found = discover(handle.fd, st.st_rdev);
        auto state = std::make_shared<state_data>();
        state->fd = handle.release();
        state->owner = ::getpid();
        state->writable = writable;
        state->layout = std::move(found);
        return state;
    }

    bool can_write() const
    {
        return writable && !poisoned && owner == ::getpid();
    }

    std::uint64_t zone_bytes() const
    {
        return layout.geometry.zone_blocks * layout.geometry.block_size;
    }

    std::vector<physical_zone> zones(std::uint32_t first, std::uint32_t count) const
    {
        require(!poisoned, errc::io, "Linux device needs reopening after failed mutation");
        require(
            first <= layout.zones && count <= layout.zones - first,
            errc::bounds,
            "physical zone range out of bounds"
        );
        std::vector<physical_zone> result;
        while (result.size() < count)
        {
            auto start = (layout.conventional_bytes + (first + result.size()) * zone_bytes()) / 512;
            auto batch = report(
                fd,
                start,
                static_cast<std::uint32_t>(std::min<std::size_t>(64, count - result.size())),
                &timing
            );
            for (const auto& z : batch)
            {
                require(
                    z.type == BLK_ZONE_TYPE_SEQWRITE_REQ && z.start == start && z.len == zone_bytes() / 512
                        && z.capacity == layout.geometry.capacity_blocks * (layout.geometry.block_size / 512),
                    errc::corrupt,
                    "Linux zone geometry changed"
                );
                physical_zone next;
                switch (z.cond)
                {
                    case BLK_ZONE_COND_EMPTY:
                        next.state = zone_state::empty;
                        break;
                    case BLK_ZONE_COND_IMP_OPEN:
                        next.state = zone_state::implicit_open;
                        break;
                    case BLK_ZONE_COND_EXP_OPEN:
                        next.state = zone_state::explicit_open;
                        break;
                    case BLK_ZONE_COND_CLOSED:
                        next.state = zone_state::closed;
                        break;
                    case BLK_ZONE_COND_FULL:
                        next.state = zone_state::full;
                        break;
                    default:
                        throw error(errc::unavailable, "physical zone is offline, read-only or unsupported");
                }
                if (next.state == zone_state::full)
                {
                    next.wp = z.capacity * 512;
                }
                else
                {
                    require(
                        z.wp >= z.start && z.wp - z.start <= z.capacity
                            && (z.wp - z.start) % (layout.geometry.block_size / 512) == 0,
                        errc::corrupt,
                        "invalid Linux write pointer"
                    );
                    next.wp = (z.wp - z.start) * 512;
                    require(
                        next.state != zone_state::empty || !next.wp,
                        errc::corrupt,
                        "nonzero empty-zone write pointer"
                    );
                }
                result.push_back(next);
                start += z.len;
            }
        }
        return result;
    }

    void remember(std::uint32_t index, physical_zone zone)
    {
        if (zone.state == zone_state::empty && !zone.wp)
        {
            nonempty.erase(index);
        }
        else
        {
            nonempty.insert_or_assign(index, zone);
        }
    }

    std::vector<physical_zone> refresh()
    {
        inventory_valid = false;
        auto all = zones(0, layout.zones);
        nonempty.clear();
        for (std::uint32_t i = 0; i < all.size(); ++i)
        {
            remember(i, all[i]);
        }
        for (auto& [index, band] : submitted)
        {
            remember(index, trust(all[index], band));
        }
        inventory_valid = can_write();
        return all;
    }

    void ensure_inventory()
    {
        require(!poisoned, errc::io, "Linux device needs reopening after failed mutation");
        if (!inventory_valid || !can_write())
        {
            refresh();
        }
    }

    // A report replaces the submitted pointer unless writes accepted for the band have not ended: the
    // device's pointer lags theirs. Returns the state the inventory records for the band, so the zone
    // budgets count a band with writes in flight as the state those writes leave it in.
    static physical_zone trust(physical_zone zone, band_pointer& band)
    {
        if (band.in_flight == 0)
        {
            band.zone = zone;
        }
        return band.zone;
    }

    // Returns the kernel's report.
    physical_zone observe(std::uint32_t index)
    {
        auto zone = zones(index, 1).front();
        const auto recorded = trust(zone, submitted[index]);
        if (inventory_valid)
        {
            remember(index, recorded);
        }
        return zone;
    }

    void forget(std::uint32_t index)
    {
        auto it = submitted.find(index);
        if (it != submitted.end() && it->second.in_flight == 0)
        {
            submitted.erase(it);
        }
    }

    // Checks a write against the band's submitted pointer and the zone budgets, then advances that
    // pointer; returns the band. Rejection leaves the device usable. The mutex is held.
    std::uint32_t reserve(std::uint64_t offset, std::size_t length)
    {
        require(can_write(), errc::read_only, "Linux data device is read-only or needs recovery");
        bounds(offset, length, zone_bytes() * layout.zones, max_member_run);
        const auto& g = layout.geometry;
        require(
            length != 0 && offset % g.block_size == 0 && length % g.block_size == 0,
            errc::invalid,
            "unaligned Linux sequential write"
        );
        auto index = static_cast<std::uint32_t>(offset / zone_bytes());
        if (!submitted.contains(index))
        {
            observe(index);
        }
        auto& band = submitted.at(index);
        auto before = band.zone;
        auto next = before;
        auto relative = offset % zone_bytes();
        auto capacity = g.capacity_blocks * g.block_size;
        require(
            before.state != zone_state::full && relative == before.wp,
            errc::invalid,
            "Linux physical write pointer mismatch"
        );
        require(
            relative <= capacity && length <= capacity - relative,
            errc::bounds,
            "Linux physical capacity exceeded"
        );
        next.wp += length;
        next.state = next.wp == capacity                         ? zone_state::full
                     : before.state == zone_state::explicit_open ? zone_state::explicit_open
                                                                 : zone_state::implicit_open;
        // The kernel can split a full-zone transfer. Its first request still
        // needs an open and active slot even when the final state is full.
        auto during = next;
        during.state =
            before.state == zone_state::explicit_open ? zone_state::explicit_open : zone_state::implicit_open;
        resources(index, during, before);
        band.zone = next;
        ++band.in_flight;
        if (inventory_valid)
        {
            remember(index, next);
        }
        return index;
    }

    // Ends a write reserve() accepted. A failed or short one poisons the device and invalidates the band.
    void settle(std::uint32_t index, bool ok)
    {
        auto it = submitted.find(index);
        if (it != submitted.end() && it->second.in_flight > 0)
        {
            --it->second.in_flight;
        }
        if (!ok)
        {
            poisoned = true;
            forget(index);
        }
    }

    void resources(std::uint32_t index, physical_zone next, physical_zone before)
    {
        auto is_open = [](zone_state s) { return s == zone_state::implicit_open || s == zone_state::explicit_open; };
        auto is_active = [&](zone_state s) { return is_open(s) || s == zone_state::closed; };
        auto& g = layout.geometry;
        if ((!g.max_open || !is_open(next.state) || is_open(before.state))
            && (!g.max_active || !is_active(next.state) || is_active(before.state)))
        {
            return;
        }
        ensure_inventory();
        auto fits = [&]
        {
            std::uint32_t open = is_open(next.state);
            std::uint32_t active = is_active(next.state);
            for (const auto& [band, z] : nonempty)
            {
                if (band != index)
                {
                    open += is_open(z.state);
                    active += is_active(z.state);
                }
            }
            return (!g.max_open || open <= g.max_open) && (!g.max_active || active <= g.max_active);
        };
        // A drive can close implicit opens autonomously. Reconcile before refusing.
        if (!fits())
        {
            refresh();
            require(fits(), errc::resource, "Linux zone resource budget exhausted");
        }
    }
};

class linux_zoned_device::metadata_impl final
    : public storage_device
    , public direct_access
    , public member_io_source
{
    std::shared_ptr<state_data> state_;

public:
    explicit metadata_impl(std::shared_ptr<state_data> state)
        : state_(std::move(state))
    {
    }

    member_io_timing& io_timing() const noexcept override
    {
        return state_->timing;
    }

    const std::string& identity() const override
    {
        return state_->id;
    }

    std::uint64_t size() const override
    {
        return state_->layout.conventional_bytes - labels_size;
    }

    const void* flush_domain() const override
    {
        return state_.get();
    }

    bool independent_member_io() const override
    {
        return true;
    }

    void write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        std::scoped_lock lock(state_->mutex);
        require(state_->can_write(), errc::read_only, "Linux metadata is read-only or needs recovery");
        bounds(offset, bytes.size(), size());
        try
        {
            write_bytes(
                state_->fd,
                labels_size + offset,
                bytes,
                state_->layout.geometry.block_size,
                true,
                {&state_->timing, true}
            );
        }
        catch (...)
        {
            state_->poisoned = true;
            throw;
        }
    }

    bool write_enabled() const override
    {
        std::scoped_lock lock(state_->mutex);
        return state_->can_write();
    }

    byte_buffer read(std::uint64_t offset, std::size_t count) const override
    {
        // Like zoned reads, pread uses only immutable geometry and
        // the pinned fd. A writer can be flushing a different CoW page.
        bounds(offset, count, size());
        return read_bytes(
            state_->fd,
            labels_size + offset,
            count,
            state_->layout.geometry.block_size,
            {&state_->timing, true}
        );
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        std::scoped_lock lock(state_->mutex);
        require(state_->can_write(), errc::read_only, "Linux metadata is read-only or needs recovery");
        bounds(offset, bytes.size(), size());
        try
        {
            write_bytes(
                state_->fd,
                labels_size + offset,
                bytes,
                state_->layout.geometry.block_size,
                false,
                {&state_->timing, true}
            );
        }
        catch (...)
        {
            state_->poisoned = true;
            throw;
        }
    }

    void flush() override
    {
        std::scoped_lock lock(state_->mutex);
        require(state_->can_write(), errc::read_only, "Linux metadata is read-only or needs recovery");
        try
        {
            persist(state_->fd, &state_->timing);
        }
        catch (...)
        {
            state_->poisoned = true;
            throw;
        }
    }

    std::uint32_t physical_block_size() const override
    {
        return state_->layout.physical_sector;
    }

    int descriptor() const override
    {
        return state_->fd;
    }

    std::uint32_t alignment() const override
    {
        return state_->layout.geometry.block_size;
    }

    std::uint32_t write_band(std::uint64_t /*offset*/) const override
    {
        return no_band;
    }

    std::uint64_t begin_read(std::uint64_t offset, std::size_t length) const override
    {
        bounds(offset, length, size());
        return labels_size + offset;
    }

    std::uint64_t begin_write(std::uint64_t offset, std::size_t length) override
    {
        std::scoped_lock lock(state_->mutex);
        require(state_->can_write(), errc::read_only, "Linux metadata is read-only or needs recovery");
        bounds(offset, length, size());
        return labels_size + offset;
    }

    void end_write(std::uint64_t /*offset*/, bool ok) noexcept override
    {
        end_flush(0, ok);
    }

    std::uint64_t begin_flush() override
    {
        std::scoped_lock lock(state_->mutex);
        require(state_->can_write(), errc::read_only, "Linux metadata is read-only or needs recovery");
        return 0;
    }

    void end_flush(std::uint64_t /*token*/, bool ok) noexcept override
    {
        if (!ok)
        {
            std::scoped_lock lock(state_->mutex);
            state_->poisoned = true;
        }
    }
};

linux_zoned_device::linux_zoned_device(std::shared_ptr<state_data> state)
    : state_(std::move(state))
    , metadata_(std::make_shared<metadata_impl>(state_))
{
}

std::shared_ptr<linux_zoned_device> linux_zoned_device::create_empty(const std::string& path)
{
    auto state = state_data::attach(path, true);
    auto result = std::shared_ptr<linux_zoned_device>(new linux_zoned_device(state));
    for (const auto& z : result->report_zones())
    {
        require(
            z.state == zone_state::empty && !z.wp,
            errc::invalid,
            "refusing to initialize nonempty sequential zones"
        );
    }
    auto usable_end = state->layout.conventional_bytes + result->size();
    if (usable_end < state->layout.device_bytes)
    {
        auto tail = report(state->fd, usable_end / 512, 1).front();
        require(
            tail.cond == BLK_ZONE_COND_EMPTY && tail.wp == tail.start,
            errc::invalid,
            "refusing to initialize a nonempty final zone fragment"
        );
    }
    for (std::uint64_t at = 0; at < state->layout.conventional_bytes;)
    {
        auto n =
            static_cast<std::size_t>(std::min<std::uint64_t>(member_transfer, state->layout.conventional_bytes - at));
        auto bytes = read_bytes(state->fd, at, n, state->layout.geometry.block_size);
        require(
            std::all_of(bytes.begin(), bytes.end(), [](auto b) { return b == 0; }),
            errc::invalid,
            "refusing to initialize nonempty conventional space"
        );
        at += n;
    }
    state->id = random_uuid();
    auto bytes = label(state->layout, state->id);
    for (std::uint64_t at : {std::uint64_t{0}, page})
    {
        write_bytes(state->fd, at, bytes, state->layout.geometry.block_size);
        persist(state->fd);
        require(
            read_bytes(state->fd, at, bytes.size(), state->layout.geometry.block_size) == bytes,
            errc::io,
            "Linux bootstrap readback failed"
        );
    }
    return result;
}

std::shared_ptr<linux_zoned_device> linux_zoned_device::open(const std::string& path, bool writable)
{
    auto state = state_data::attach(path, writable);
    std::optional<byte_buffer> selected;
    for (std::uint64_t at : {std::uint64_t{0}, page})
    {
        auto payload =
            try_or_none([&] { return unframe(read_bytes(state->fd, at, page, state->layout.geometry.block_size)); });
        if (!payload)
        {
            continue;
        }
        require(!selected || *selected == *payload, errc::corrupt, "conflicting Linux member bootstraps");
        selected = std::move(payload);
    }
    const auto& bootstrap = require_value(selected, errc::corrupt, "no valid Linux member bootstrap");
    decoder d{bootstrap};
    require(d.string() == "tauSHORA-linux-zoned" && d.u32() == 1, errc::unsupported, "unknown Linux member format");
    state->id = d.string();
    require(state->id.size() == 36, errc::corrupt, "invalid Linux member identity");
    require(
        unframe(label(state->layout, state->id)) == bootstrap,
        errc::corrupt,
        "Linux member hardware identity or geometry mismatch"
    );
    return std::shared_ptr<linux_zoned_device>(new linux_zoned_device(std::move(state)));
}

member_io_timing& linux_zoned_device::io_timing() const noexcept
{
    return state_->timing;
}

const std::string& linux_zoned_device::identity() const
{
    return state_->id;
}

std::uint64_t linux_zoned_device::size() const
{
    return state_->zone_bytes() * state_->layout.zones;
}

const physical_geometry& linux_zoned_device::geometry() const
{
    return state_->layout.geometry;
}

bool linux_zoned_device::write_enabled() const
{
    std::scoped_lock lock(state_->mutex);
    return state_->can_write();
}

byte_buffer linux_zoned_device::read(std::uint64_t offset, std::size_t count) const
{
    // Geometry and fd are immutable for the lifetime of this pinned adapter.
    bounds(offset, count, size());
    return read_bytes(
        state_->fd,
        state_->layout.conventional_bytes + offset,
        count,
        geometry().block_size,
        {&state_->timing}
    );
}

std::vector<physical_zone> linux_zoned_device::report_zones() const
{
    std::scoped_lock lock(state_->mutex);
    return state_->refresh();
}

physical_zone linux_zoned_device::report_zone(std::uint32_t index) const
{
    std::scoped_lock lock(state_->mutex);
    return state_->observe(index);
}

std::map<std::uint32_t, physical_zone> linux_zoned_device::nonempty_zones() const
{
    std::scoped_lock lock(state_->mutex);
    state_->ensure_inventory();
    return state_->nonempty;
}

void linux_zoned_device::merge_inventory(std::span<reclaim_observation> bands, std::uint16_t bit) const
{
    std::scoped_lock lock(state_->mutex);
    state_->ensure_inventory();
    require(state_->layout.zones >= bands.size(), errc::io, "short physical inventory");
    for (const auto& [index, zone] : state_->nonempty)
    {
        if (index >= bands.size())
        {
            break;
        }
        bands[index].merge(zone, bit);
    }
}

void linux_zoned_device::verify_run(std::uint64_t offset, std::span<const std::uint8_t> expected) const
{
    bounds(offset, expected.size(), size(), max_member_run);
    const auto block = geometry().block_size;
    require(
        !expected.empty() && offset % block == 0 && expected.size() % block == 0,
        errc::invalid,
        "unaligned Linux member verification"
    );
    const auto relative = offset % state_->zone_bytes();
    const auto capacity = geometry().capacity_blocks * block;
    require(
        relative <= capacity && expected.size() <= capacity - relative,
        errc::bounds,
        "verification outside Linux zone capacity"
    );
    aligned_buffer buffer(expected.size());
    direct_read(
        state_->fd,
        state_->layout.conventional_bytes + offset,
        buffer.pointer,
        expected.size(),
        {&state_->timing}
    );
    require(
        std::memcmp(buffer.pointer, expected.data(), expected.size()) == 0,
        errc::corrupt,
        "native stripe failed readback verification"
    );
}

void linux_zoned_device::write(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    bounds(offset, bytes.size(), size());
    write_run(offset, bytes, false);
}

void linux_zoned_device::write_durable(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    bounds(offset, bytes.size(), size());
    write_run(offset, bytes, true);
}

void linux_zoned_device::write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable)
{
    std::scoped_lock lock(state_->mutex);
    const auto index = state_->reserve(offset, bytes.size());
    try
    {
        write_bytes(
            state_->fd,
            state_->layout.conventional_bytes + offset,
            bytes,
            geometry().block_size,
            durable,
            {&state_->timing}
        );
    }
    catch (...)
    {
        state_->settle(index, false);
        throw;
    }
    state_->settle(index, true);
}

void linux_zoned_device::flush()
{
    std::scoped_lock lock(state_->mutex);
    require(state_->can_write(), errc::read_only, "Linux device is read-only or needs recovery");
    try
    {
        persist(state_->fd, &state_->timing);
    }
    catch (...)
    {
        state_->poisoned = true;
        throw;
    }
}

void linux_zoned_device::manage_zone(std::uint32_t index, zone_op operation)
{
    std::scoped_lock lock(state_->mutex);
    require(state_->can_write(), errc::read_only, "Linux device is read-only or needs recovery");
    auto before = state_->observe(index);
    auto next = before;
    unsigned long command = 0;
    member_io_op op;
    switch (operation)
    {
        case zone_op::open:
            require(before.state != zone_state::full, errc::invalid, "cannot open full Linux zone");
            next.state = zone_state::explicit_open;
            command = BLKOPENZONE;
            op = member_io_op::zone_open;
            break;
        case zone_op::close:
            if (before.state != zone_state::implicit_open && before.state != zone_state::explicit_open)
            {
                return;
            }
            next.state = next.wp ? zone_state::closed : zone_state::empty;
            command = BLKCLOSEZONE;
            op = member_io_op::zone_close;
            break;
        case zone_op::finish:
            next.state = zone_state::full;
            next.wp = geometry().capacity_blocks * geometry().block_size;
            command = BLKFINISHZONE;
            op = member_io_op::zone_finish;
            break;
        case zone_op::reset:
            next = {};
            command = BLKRESETZONE;
            op = member_io_op::zone_reset;
            break;
        default:
            throw error(errc::unsupported, "unknown Linux zone operation");
    }
    state_->resources(index, next, before);
    blk_zone_range range{
        (state_->layout.conventional_bytes + index * state_->zone_bytes()) / 512,
        state_->zone_bytes() / 512
    };
    try
    {
        member_io_timer timer(&state_->timing);
        const auto status = ioctl(state_->fd, command, &range);
        timer.finish(op, 0, status);
        require(status == 0, errc::io, failure("Linux zone management"));
        if (state_->inventory_valid)
        {
            state_->observe(index);
        }
        else
        {
            state_->forget(index);
        }
    }
    catch (...)
    {
        state_->poisoned = true;
        state_->forget(index);
        throw;
    }
}

std::uint32_t linux_zoned_device::physical_block_size() const
{
    return state_->layout.physical_sector;
}

int linux_zoned_device::descriptor() const
{
    return state_->fd;
}

std::uint32_t linux_zoned_device::alignment() const
{
    return geometry().block_size;
}

std::uint32_t linux_zoned_device::write_band(std::uint64_t offset) const
{
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(offset / state_->zone_bytes(), no_band - 1));
}

std::uint64_t linux_zoned_device::begin_read(std::uint64_t offset, std::size_t length) const
{
    bounds(offset, length, size(), max_member_run);
    return state_->layout.conventional_bytes + offset;
}

std::uint64_t linux_zoned_device::begin_write(std::uint64_t offset, std::size_t length)
{
    std::scoped_lock lock(state_->mutex);
    state_->reserve(offset, length);
    return state_->layout.conventional_bytes + offset;
}

void linux_zoned_device::end_write(std::uint64_t offset, bool ok) noexcept
{
    std::scoped_lock lock(state_->mutex);
    state_->settle(static_cast<std::uint32_t>(offset / state_->zone_bytes()), ok);
}

std::uint64_t linux_zoned_device::begin_flush()
{
    std::scoped_lock lock(state_->mutex);
    require(state_->can_write(), errc::read_only, "Linux device is read-only or needs recovery");
    return 0;
}

void linux_zoned_device::end_flush(std::uint64_t /*token*/, bool ok) noexcept
{
    if (!ok)
    {
        std::scoped_lock lock(state_->mutex);
        state_->poisoned = true;
    }
}

zoned_file_set open_zoned_members(std::span<const std::string> paths, bool writable)
{
    zoned_file_set result;
    for (const auto& path : paths)
    {
        struct stat st{};
        require(::stat(path.c_str(), &st) == 0, errc::io, failure("member stat"));
        if (S_ISBLK(st.st_mode))
        {
            auto device = linux_zoned_device::open(path, writable);
            result.metadata.push_back(device->metadata());
            result.data.push_back(std::move(device));
        }
        else
        {
            auto device = file_zoned_device::open(path, writable);
            result.metadata.push_back(device->metadata());
            result.data.push_back(std::move(device));
        }
    }
    require(!result.data.empty(), errc::invalid, "no native members supplied");
    return result;
}
} // namespace tau::shora
