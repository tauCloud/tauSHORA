// Disposable-VM ublk transport. Default mode is volatile; --native connects
// the persistent native engine to designated file or Linux zoned members.
#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/control/control.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/frontend/dispatch.hpp>
#include "native_write_buffer.hpp"
#include "pool_balance_json.hpp"
#include "pool_zone_budget.hpp"
#include "ublk_pending.hpp"
#include "ublk_read_workers.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <liburing.h>
#include <linux/blkzoned.h>
#include <linux/falloc.h>
#include <linux/ublk_cmd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace
{
constexpr unsigned default_depth = 16, buffer_size = 128 * 1024;
constexpr std::uint64_t zone_sectors = 64 * 1024 * 2;
constexpr std::uint64_t total_sectors = 1024 * 1024 * 2;
constexpr std::uint64_t native_server_marker = 0x74617553484f5241ULL;
static_assert(std::atomic<std::sig_atomic_t>::is_always_lock_free);
std::atomic<std::sig_atomic_t> stopped{0};
std::atomic<std::sig_atomic_t> grow_requested{0};
std::atomic<std::sig_atomic_t> resume_requested{0};

void signal_stop(int)
{
    stopped = 1;
}

void signal_grow(int)
{
    grow_requested = 1;
}

void signal_resume(int)
{
    resume_requested = 1;
}

// Linux 6.16 UAPI values; keep building with Debian 13's baseline headers.
constexpr std::uint64_t update_size_feature = 1ULL << 10;
constexpr unsigned update_size_command = _IOWR('u', 0x15, ublksrv_ctrl_cmd);

void ensure(bool ok, const char* message)
{
    if (!ok)
    {
        throw std::runtime_error(message);
    }
}

struct io_ring
{
    io_uring ring{};

    io_ring()
    {
        ensure(io_uring_queue_init(32, &ring, IORING_SETUP_SQE128) == 0, "io_uring setup failed");
    }

    ~io_ring()
    {
        io_uring_queue_exit(&ring);
    }

    io_ring(const io_ring&) = delete;
};

struct file_descriptor
{
    int fd = -1;

    ~file_descriptor()
    {
        if (fd >= 0)
        {
            close(fd);
        }
    }
};

// liburing allocates 128-byte entries for IORING_SETUP_SQE128, although its
// returned pointer names the 64-byte base type. Keep this bounded copy separate
// so GCC does not infer the smaller base-object allocation when inlining.
[[gnu::noinline]] void copy_admin_command(void* allocation, const ublksrv_ctrl_cmd& command)
{
    static_assert(sizeof(io_uring_sqe) == 64 && sizeof(command) <= 128 - offsetof(io_uring_sqe, cmd));
    std::memcpy(static_cast<std::byte*>(allocation) + offsetof(io_uring_sqe, cmd), &command, sizeof(command));
}

int admin(
    io_ring& ring,
    int fd,
    unsigned op,
    unsigned id,
    void* buffer = nullptr,
    unsigned len = 0,
    std::uint64_t data = 0
)
{
    auto* sqe = io_uring_get_sqe(&ring.ring);
    ensure(sqe, "admin SQ full");
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = fd;
    sqe->cmd_op = op;
    ublksrv_ctrl_cmd cmd{};
    cmd.dev_id = id;
    cmd.queue_id = UINT16_MAX;
    cmd.addr = reinterpret_cast<std::uintptr_t>(buffer);
    cmd.len = static_cast<__u16>(len);
    cmd.data[0] = data;
    copy_admin_command(sqe, cmd);
    int ret;
    do
    {
        ret = io_uring_submit_and_wait(&ring.ring, 1);
    } while (ret == -EINTR);
    ensure(ret >= 0, "admin submission failed");
    io_uring_cqe* cqe = nullptr;
    ensure(io_uring_wait_cqe(&ring.ring, &cqe) == 0, "admin completion failed");
    ret = cqe->res;
    io_uring_cqe_seen(&ring.ring, cqe);
    return ret;
}

void submit(io_ring& ring, int fd, unsigned tag, bool commit, int result = 0, std::uint64_t append = 0)
{
    auto* sqe = io_uring_get_sqe(&ring.ring);
    ensure(sqe, "I/O SQ full");
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = fd;
    sqe->cmd_op = commit ? UBLK_U_IO_COMMIT_AND_FETCH_REQ : UBLK_U_IO_FETCH_REQ;
    ublksrv_io_cmd cmd{};
    cmd.tag = static_cast<__u16>(tag);
    cmd.result = result;
    cmd.zone_append_lba = append;
    std::memcpy(sqe->cmd, &cmd, sizeof(cmd));
    sqe->user_data = tag;
}

class export_backend
{
public:
    static constexpr int deferred = tau::shora::lab::deferred_io; // Internal result, never sent to Linux.
    virtual ~export_backend() = default;

    virtual unsigned queue_depth() const
    {
        return default_depth;
    }

    virtual bool poll()
    {
        return false;
    }

    virtual std::vector<int> batch(int, std::span<const unsigned>, const ublksrv_io_desc*)
    {
        return {};
    }

    virtual bool conflicts(const ublksrv_io_desc&, const ublksrv_io_desc&) const
    {
        return false;
    }

    virtual int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t& append) = 0;

    virtual void grow()
    {
        throw std::runtime_error("backend does not support direct growth");
    }

    virtual ublk_params parameters() const = 0;

    virtual void maintain()
    {
    }

    virtual void finish()
    {
    }

    virtual bool ready(const ublksrv_io_desc&)
    {
        return true;
    }

    virtual void resume_maintenance()
    {
        throw std::runtime_error("backend has no persistent rebuild");
    }
};

class volatile_backend final : public export_backend
{
    file_descriptor data_;
    std::vector<blk_zone> zones_;
    std::uint64_t append_requests_ = 0;
    std::uint64_t capacity_ = total_sectors;
    std::mutex mutex_;

public:
    volatile_backend()
    {
        data_.fd = open("/var/tmp", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        ensure(
            data_.fd >= 0 && ftruncate(data_.fd, total_sectors * 512) == 0,
            "temporary sparse backing creation failed"
        );
        for (std::uint64_t start = 0; start < total_sectors; start += zone_sectors)
        {
            blk_zone z{};
            z.start = start;
            z.len = zone_sectors;
            z.capacity = zone_sectors;
            z.wp = start;
            z.type = BLK_ZONE_TYPE_SEQWRITE_REQ;
            z.cond = BLK_ZONE_COND_EMPTY;
            zones_.push_back(z);
        }
    }

    ~volatile_backend()
    {
        std::cout << "zone_append_requests=" << append_requests_ << std::endl;
    }

    ublk_params parameters() const override
    {
        ublk_params p{};
        p.len = sizeof(p);
        p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_ZONED;
        p.basic.attrs = UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA;
        p.basic.logical_bs_shift = 9;
        p.basic.physical_bs_shift = 12;
        p.basic.io_min_shift = 9;
        p.basic.io_opt_shift = 12;
        p.basic.max_sectors = buffer_size / 512;
        p.basic.chunk_sectors = zone_sectors;
        p.basic.dev_sectors = total_sectors;
        p.zoned.max_zone_append_sectors = buffer_size / 512;
        return p;
    }

    void grow() override
    {
        std::lock_guard lock(mutex_);
        ensure(capacity_ == total_sectors, "lab grows only once");
        ensure(ftruncate(data_.fd, total_sectors * 2 * 512) == 0, "backing growth failed");
        for (auto start = capacity_; start < total_sectors * 2; start += zone_sectors)
        {
            blk_zone z{};
            z.start = start;
            z.len = zone_sectors;
            z.capacity = zone_sectors;
            z.wp = start;
            z.type = BLK_ZONE_TYPE_SEQWRITE_REQ;
            z.cond = BLK_ZONE_COND_EMPTY;
            zones_.push_back(z);
        }
        capacity_ = total_sectors * 2;
    }

    int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t& append) override
    {
        std::lock_guard lock(mutex_);
        unsigned op = io.op_flags & 0xff;
        auto start = io.start_sector;
        auto count = io.nr_sectors;
        if (op == UBLK_IO_OP_ZONE_APPEND)
        {
            ++append_requests_;
        }
        auto position = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tag) << UBLK_TAG_OFF));
        if (op == UBLK_IO_OP_FLUSH)
        {
            return fsync(data_.fd) == 0 ? 0 : -errno;
        }
        if (op == UBLK_IO_OP_REPORT_ZONES)
        {
            auto index = start / zone_sectors;
            if (index >= zones_.size())
            {
                return -EINVAL;
            }
            auto n = std::min<std::size_t>(io.nr_zones, zones_.size() - index);
            auto bytes = n * sizeof(blk_zone);
            auto done = pwrite(cfd, zones_.data() + index, bytes, position);
            return done == static_cast<ssize_t>(bytes) ? static_cast<int>(bytes) : -EIO;
        }
        if (op == UBLK_IO_OP_ZONE_RESET_ALL)
        {
            if (fallocate(data_.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, capacity_ * 512))
            {
                return -errno;
            }
            for (auto& z : zones_)
            {
                z.wp = z.start;
                z.cond = BLK_ZONE_COND_EMPTY;
            }
            return 0;
        }
        if (start >= capacity_)
        {
            return -EINVAL;
        }
        auto& z = zones_[start / zone_sectors];
        if (op == UBLK_IO_OP_ZONE_OPEN || op == UBLK_IO_OP_ZONE_CLOSE || op == UBLK_IO_OP_ZONE_FINISH
            || op == UBLK_IO_OP_ZONE_RESET)
        {
            if (start != z.start)
            {
                return -EINVAL;
            }
            if (op == UBLK_IO_OP_ZONE_RESET)
            {
                if (fallocate(data_.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, z.start * 512, z.len * 512))
                {
                    return -errno;
                }
                z.wp = z.start;
                z.cond = BLK_ZONE_COND_EMPTY;
            }
            else if (op == UBLK_IO_OP_ZONE_FINISH)
            {
                z.wp = z.start + z.capacity;
                z.cond = BLK_ZONE_COND_FULL;
            }
            else if (op == UBLK_IO_OP_ZONE_OPEN)
            {
                if (z.cond == BLK_ZONE_COND_FULL)
                {
                    return -EIO;
                }
                z.cond = BLK_ZONE_COND_EXP_OPEN;
            }
            else if (z.cond == BLK_ZONE_COND_IMP_OPEN || z.cond == BLK_ZONE_COND_EXP_OPEN)
            {
                z.cond = z.wp == z.start ? BLK_ZONE_COND_EMPTY : BLK_ZONE_COND_CLOSED;
            }
            return 0;
        }
        if (count == 0 || count > buffer_size / 512 || count > capacity_ - start)
        {
            return -EINVAL;
        }
        std::vector<std::uint8_t> buffer(count * 512);
        if (op == UBLK_IO_OP_READ)
        {
            auto n = pread(data_.fd, buffer.data(), buffer.size(), start * 512);
            if (n != static_cast<ssize_t>(buffer.size()))
            {
                return -EIO;
            }
            n = pwrite(cfd, buffer.data(), buffer.size(), position);
            return n == static_cast<ssize_t>(buffer.size()) ? static_cast<int>(n) : -EIO;
        }
        if (op != UBLK_IO_OP_WRITE && op != UBLK_IO_OP_ZONE_APPEND)
        {
            return -EOPNOTSUPP;
        }
        if (op == UBLK_IO_OP_ZONE_APPEND)
        {
            if (start != z.start)
            {
                return -EINVAL;
            }
            start = z.wp;
        }
        if (start != z.wp || count > z.start + z.capacity - z.wp || z.cond == BLK_ZONE_COND_FULL)
        {
            std::cerr << "write rejected: sector=" << start << " count=" << count << " wp=" << z.wp
                      << " condition=" << unsigned(z.cond) << '\n';
            return -EIO;
        }
        auto n = pread(cfd, buffer.data(), buffer.size(), position);
        if (n != static_cast<ssize_t>(buffer.size()))
        {
            return -EIO;
        }
        n = pwrite(data_.fd, buffer.data(), buffer.size(), start * 512);
        if (n != static_cast<ssize_t>(buffer.size()))
        {
            return -EIO;
        }
        z.wp += count;
        // In USER_COPY mode this union must remain zero for ordinary WRITE.
        if (op == UBLK_IO_OP_ZONE_APPEND)
        {
            append = start;
        }
        if (z.wp == z.start + z.capacity)
        {
            z.cond = BLK_ZONE_COND_FULL;
        }
        else if (z.cond != BLK_ZONE_COND_EXP_OPEN)
        {
            z.cond = BLK_ZONE_COND_IMP_OPEN;
        }
        if ((io.op_flags & UBLK_IO_F_FUA) && fsync(data_.fd))
        {
            return -errno;
        }
        return static_cast<int>(buffer.size());
    }
};

struct native_session
{
    std::shared_ptr<tau::shora::stripe_array> array;
    tau::shora::physical_geometry geometry;
};

native_session open_native(const std::vector<std::string>& paths, bool read_only = false)
{
    using namespace tau::shora;
    auto members = open_zoned_members(paths, !read_only);
    auto store = checkpoint_store::assemble(members.metadata, !read_only);
    if (!read_only && (!store.healthy() || store.maintenance()))
    {
        std::cout << "recovering incomplete metadata publication" << std::endl;
        if (!store.maintenance())
        {
            store.begin_repair();
        }
        while (!store.step_maintenance())
        {
        }
    }
    auto array = std::make_shared<stripe_array>(std::move(store), members.data);
    // Index reconstruction is part of metadata assembly before exposing writes.
    // A paused native data-copy job remains paused through this preparation.
    if (!read_only)
    {
        while (!array->prepare_index_step())
        {
        }
    }
    ensure(read_only || array->writable(), "native export requires every member exclusively writable");
    return {std::move(array), members.data.front()->geometry()};
}

class native_backend final : public export_backend
{
    std::shared_ptr<tau::shora::stripe_array> array_;
    std::shared_ptr<void> lease_;
    std::string volume_;
    ublk_params parameters_{};
    std::uint64_t read_batches_ = 0, read_tags_ = 0, random_tags_ = 0;
    std::optional<tau::shora::lab::read_workers> read_workers_;
    bool read_only_;
    std::shared_ptr<tau::shora::lab::native_write_buffer> write_buffer_;

public:
    static int error_code(tau::shora::errc code)
    {
        using tau::shora::errc;
        switch (code)
        {
            case errc::invalid:
            case errc::bounds:
                return -EINVAL;
            case errc::no_space:
                return -ENOSPC;
            case errc::read_only:
                return -EROFS;
            case errc::unsupported:
                return -EOPNOTSUPP;
            case errc::resource:
                return -EBUSY;
            default:
                return -EIO;
        }
    }

    static int copy_to_request(int fd, const void* data, std::size_t length, off_t position)
    {
        ssize_t result;
        do
        {
            result = pwrite(fd, data, length, position);
        } while (result < 0 && errno == EINTR);
        return result == static_cast<ssize_t>(length) ? static_cast<int>(result) : -EIO;
    }

public:
    native_backend(
        std::string volume,
        const native_session& session,
        std::uint32_t reserved_zones = 0,
        bool read_only = false,
        bool buffered = false,
        tau::shora::stripe_verification verification = tau::shora::stripe_verification::on_commit,
        unsigned batch_mib = 64
    )
        : array_(session.array)
        , lease_(array_->acquire_volume(volume))
        , volume_(std::move(volume))
        , read_only_(read_only)
    {
        using namespace tau::shora;
        array_->enable_fragment_cache();
        if (buffered)
        {
            write_buffer_ = std::make_shared<lab::native_write_buffer>(
                *array_,
                volume_,
                lease_,
                verification,
                std::size_t(batch_mib) << 20
            );
        }
        auto zones = array_->report_volume(volume_);
        auto factor = array_->block_size() / 512;
        auto& p = parameters_;
        p.len = sizeof(p);
        p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_ZONED;
        p.basic.attrs =
            UBLK_ATTR_FUA | (buffered ? UBLK_ATTR_VOLATILE_CACHE : 0) | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
        p.basic.logical_bs_shift = static_cast<__u8>(std::countr_zero(array_->block_size()));
        p.basic.physical_bs_shift = p.basic.logical_bs_shift;
        p.basic.io_min_shift = p.basic.logical_bs_shift;
        p.basic.io_opt_shift = 16;
        auto length = checked_mul(zones.front().length, factor);
        ensure(length <= UINT32_MAX, "native zone exceeds ublk chunk field");
        p.basic.max_sectors = 1024 * 1024 / 512;
        p.basic.chunk_sectors = static_cast<__u32>(length);
        p.basic.dev_sectors = checked_mul(zones.size(), length);
        p.zoned.max_zone_append_sectors = p.basic.max_sectors;
        auto geometry = session.geometry;
        auto active_reserve = reserved_zones + (array_->rebuild_status() ? 2U : 1U);
        ensure(
            !geometry.max_open || geometry.max_open > reserved_zones,
            "insufficient open-zone budget for paired exports"
        );
        ensure(
            !geometry.max_active || geometry.max_active > active_reserve,
            "insufficient active-zone budget for native export"
        );
        p.zoned.max_open_zones = geometry.max_open ? geometry.max_open - reserved_zones : 0;
        p.zoned.max_active_zones = geometry.max_active ? geometry.max_active - active_reserve : 0;
    }

    static std::vector<int> complete_reads(
        tau::shora::lab::read_workers& workers,
        std::span<const tau::shora::lab::read_workers::read_function> reads,
        int fd,
        std::span<const unsigned> tags
    )
    {
        const auto completed = workers.run(reads);
        std::vector<int> result(reads.size());
        for (std::size_t i = 0; i < reads.size(); ++i)
        {
            if (completed[i].error)
            {
                try
                {
                    std::rethrow_exception(completed[i].error);
                }
                catch (const tau::shora::error& e)
                {
                    result[i] = error_code(e.code);
                }
            }
            else
            {
                const auto& bytes = completed[i].bytes;
                auto pos = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tags[i]) << UBLK_TAG_OFF));
                result[i] = copy_to_request(fd, bytes.data(), bytes.size(), pos);
            }
        }
        return result;
    }

    std::vector<int> batch(int fd, std::span<const unsigned> tags, const ublksrv_io_desc* desc) override
    {
        using namespace tau::shora;
        const auto& first = desc[tags.front()];
        const auto factor = array_->block_size() / 512;
        if ((first.op_flags & 0xff) != UBLK_IO_OP_READ || first.start_sector % factor)
        {
            return {};
        }
        const auto limit = array_->stripe_io_limit() / 512;
        std::size_t count = 0, sectors = 0;
        for (auto tag : tags)
        {
            const auto& io = desc[tag];
            if (io.op_flags != first.op_flags || io.start_sector != first.start_sector + sectors || !io.nr_sectors
                || io.nr_sectors % factor || io.nr_sectors > parameters_.basic.max_sectors
                || io.nr_sectors > limit - sectors)
            {
                break;
            }
            sectors += io.nr_sectors;
            ++count;
        }
        try
        {
            if (count < 2 && first.nr_sectors == 8)
            {
                if (write_buffer_)
                {
                    write_buffer_->flush();
                }
                std::vector<lab::read_workers::read_function> reads;
                for (auto tag : tags)
                {
                    const auto& io = desc[tag];
                    if (reads.size() == 8 || io.op_flags != first.op_flags || io.nr_sectors != 8
                        || io.start_sector % factor)
                    {
                        break;
                    }
                    auto read = array_->prepare_stripe_read(volume_, io.start_sector / factor, 8 / factor);
                    if (!read)
                    {
                        break;
                    }
                    reads.push_back(std::move(read));
                }
                if (reads.size() < 2)
                {
                    return {};
                }
                if (!read_workers_)
                {
                    try
                    {
                        read_workers_.emplace(8);
                    }
                    catch (const std::system_error&)
                    {
                        return {};
                    }
                }
                random_tags_ += reads.size();
                return complete_reads(*read_workers_, reads, fd, tags);
            }
            if (count < 2)
            {
                return {};
            }
            std::vector<int> results(count);
            if (write_buffer_)
            {
                write_buffer_->flush();
            }
            auto bytes = array_->read_volume(volume_, first.start_sector / factor, sectors / factor);
            std::size_t offset = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto tag = tags[i];
                const auto length = desc[tag].nr_sectors * 512U;
                auto pos = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tag) << UBLK_TAG_OFF));
                results[i] = copy_to_request(fd, bytes.data() + offset, length, pos);
                offset += length;
            }
            ++read_batches_;
            read_tags_ += count;
            return results;
        }
        catch (const error&)
        {
            // Retry each request independently so a bad shard in a neighbouring
            // request cannot make an otherwise readable tag fail.
            return {};
        }
    }

    ~native_backend() override
    {
        if (write_buffer_)
        {
            auto stats = write_buffer_->stats();
            std::cout << "native_write_cache runs=" << stats.runs << " bytes=" << stats.bytes
                      << " largest=" << stats.largest << std::endl;
        }
        std::cout << "native_read batches=" << read_batches_ << " coalesced_tags=" << read_tags_
                  << " parallel_random_tags=" << random_tags_ << std::endl;
    }

    auto write_buffer() const
    {
        return write_buffer_;
    }

    void finish() override
    {
        if (write_buffer_)
        {
            write_buffer_->flush();
        }
    }

    void maintain() override
    {
        if (read_only_)
        {
            return;
        }
        if (auto job = array_->rebuild_status(); job && !job->paused && array_->step_rebuild())
        {
            std::cout << "native member rebuild completed" << std::endl;
        }
        if (auto job = array_->maintenance_status(); job && !job->paused && array_->step_maintenance())
        {
            std::cout << "native maintenance completed" << std::endl;
        }
    }

    void resume_maintenance() override
    {
        ensure(!read_only_, "read-only export cannot resume rebuilding");
        if (array_->rebuild_status())
        {
            array_->pause_rebuild(false);
        }
        if (array_->maintenance_status())
        {
            array_->pause_maintenance(false);
        }
    }

    ublk_params parameters() const override
    {
        return parameters_;
    }

    int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t& append) override
    {
        using namespace tau::shora;
        try
        {
            auto op = io.op_flags & 0xff;
            auto position = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tag) << UBLK_TAG_OFF));
            const bool write = op == UBLK_IO_OP_WRITE || op == UBLK_IO_OP_ZONE_APPEND;
            if (write_buffer_ && !write)
            {
                write_buffer_->flush();
            }
            frontend_request request;
            request.volume = volume_;
            request.sector = io.start_sector;
            request.sectors = io.nr_sectors;
            if (op == UBLK_IO_OP_REPORT_ZONES)
            {
                request.op = opcode::report;
                request.sectors = 0;
                auto result = dispatch(*array_, request, lease_);
                std::vector<blk_zone> zones;
                for (std::size_t i = 0; i < std::min<std::size_t>(io.nr_zones, result.zones.size()); ++i)
                {
                    const auto& r = result.zones[i];
                    blk_zone z{};
                    z.start = r.start_sector;
                    z.len = r.length_sectors;
                    z.capacity = r.capacity_sectors;
                    z.wp = r.wp_sector;
                    z.type = BLK_ZONE_TYPE_SEQWRITE_REQ;
                    switch (r.state)
                    {
                        case zone_state::empty:
                            z.cond = BLK_ZONE_COND_EMPTY;
                            break;
                        case zone_state::implicit_open:
                            z.cond = BLK_ZONE_COND_IMP_OPEN;
                            break;
                        case zone_state::explicit_open:
                            z.cond = BLK_ZONE_COND_EXP_OPEN;
                            break;
                        case zone_state::closed:
                            z.cond = BLK_ZONE_COND_CLOSED;
                            break;
                        case zone_state::full:
                            z.cond = BLK_ZONE_COND_FULL;
                            break;
                    }
                    zones.push_back(z);
                }
                return copy_to_request(cfd, zones.data(), zones.size() * sizeof(blk_zone), position);
            }
            if (op == UBLK_IO_OP_ZONE_RESET_ALL)
            {
                auto zones = array_->report_volume(volume_);
                for (std::uint32_t i = 0; i < zones.size(); ++i)
                {
                    array_->manage_volume(volume_, i, zone_op::reset, lease_);
                }
                return 0;
            }
            if (op == UBLK_IO_OP_FLUSH)
            {
                array_->flush();
                return 0;
            }
            if (op == UBLK_IO_OP_ZONE_OPEN || op == UBLK_IO_OP_ZONE_CLOSE || op == UBLK_IO_OP_ZONE_FINISH
                || op == UBLK_IO_OP_ZONE_RESET)
            {
                require(
                    !io.nr_sectors || io.nr_sectors == parameters_.basic.chunk_sectors,
                    errc::invalid,
                    "unexpected zone command length"
                );
                request.sectors = parameters_.basic.chunk_sectors;
                request.op = op == UBLK_IO_OP_ZONE_OPEN     ? opcode::open
                             : op == UBLK_IO_OP_ZONE_CLOSE  ? opcode::close
                             : op == UBLK_IO_OP_ZONE_FINISH ? opcode::finish
                                                            : opcode::reset;
                dispatch(*array_, request, lease_);
                return 0;
            }
            require(
                io.nr_sectors && io.nr_sectors <= parameters_.basic.max_sectors,
                errc::bounds,
                "native ublk I/O too large"
            );
            if (op == UBLK_IO_OP_READ)
            {
                request.op = opcode::read;
                auto response = dispatch(*array_, request, lease_);
                return copy_to_request(cfd, response.data.data(), response.data.size(), position);
            }
            if (op == UBLK_IO_OP_WRITE_ZEROES)
            {
                request.op = opcode::write_zeroes;
                dispatch(*array_, request, lease_);
                return static_cast<int>(io.nr_sectors * 512);
            }
            if (op != UBLK_IO_OP_WRITE && op != UBLK_IO_OP_ZONE_APPEND)
            {
                return -EOPNOTSUPP;
            }
            request.op = op == UBLK_IO_OP_WRITE ? opcode::write : opcode::append;
            const auto size = io.nr_sectors * 512U;
            auto fill = [&](std::span<std::uint8_t> data)
            {
                ssize_t copied;
                do
                {
                    copied = pread(cfd, data.data(), data.size(), position);
                } while (copied < 0 && errno == EINTR);
                require(copied == static_cast<ssize_t>(data.size()), errc::io, "incomplete ublk write payload");
            };
            if (write_buffer_)
            {
                auto factor = array_->block_size() / 512;
                require(
                    io.start_sector % factor == 0 && io.nr_sectors % factor == 0,
                    errc::invalid,
                    "unaligned buffered write"
                );
                auto offset = write_buffer_->write_from(
                    io.start_sector / factor,
                    size,
                    op == UBLK_IO_OP_ZONE_APPEND,
                    (io.op_flags & UBLK_IO_F_FUA) != 0,
                    fill
                );
                if (op == UBLK_IO_OP_ZONE_APPEND)
                {
                    append = offset * factor;
                }
            }
            else
            {
                request.data.resize(size);
                fill(request.data);
                auto response = dispatch(*array_, request, lease_);
                if (op == UBLK_IO_OP_ZONE_APPEND)
                {
                    append = response.append_sector;
                }
            }
            return static_cast<int>(size);
        }
        catch (const error& error)
        {
            std::cerr << "native request: " << error.what() << '\n';
            return error_code(error.code);
        }
    }
};

struct pool_session
{
    std::vector<native_session> sessions;
    std::shared_ptr<tau::shora::storage_pool> pool;
    bool read_only;
    std::atomic<bool> failed{false};
    // Serialize enrollment/migration starts with the final readiness check and I/O.
    // A ready() result alone can become stale before process() acquires the pool.
    std::mutex administration;
    // Accessed only by the main/management thread; workers hold their own token.
    std::map<std::string, std::weak_ptr<void>> zoned_leases;

    tau::shora::storage_pool::volume_leases owning_leases() const
    {
        tau::shora::storage_pool::volume_leases result;
        for (const auto& [name, weak] : zoned_leases)
        {
            if (auto token = weak.lock())
            {
                result.emplace(name, std::move(token));
            }
        }
        return result;
    }

    bool block_only;

    void check_group(const native_session& group, bool conventional_only) const
    {
        tau::shora::lab::check_pool_zone_budget(
            group.geometry,
            group.array->report_zones().size(),
            conventional_only,
            read_only
        );
    }

    pool_session(std::vector<native_session> members, bool ro, bool conventional_only)
        : sessions(std::move(members))
        , read_only(ro)
        , block_only(conventional_only)
    {
        std::vector<std::shared_ptr<tau::shora::stripe_array>> arrays;
        for (const auto& s : sessions)
        {
            check_group(s, block_only);
            arrays.push_back(s.array);
        }
        pool = std::make_shared<tau::shora::storage_pool>(std::move(arrays));
        for (std::uint32_t i = 0; i < pool->groups().size(); ++i)
        {
            ensure(pool->group_available(i), "pool export requires every committed group");
            ensure(read_only || pool->group_writable(i), "pool export requires every group writable");
        }
    }

    void maintain()
    {
        if (read_only)
        {
            return;
        }
        try
        {
            for (std::uint32_t i = 0; i < pool->groups().size(); ++i)
            {
                if (auto job = pool->group_rebuild_status(i); job && !job->paused)
                {
                    pool->step_group_rebuild(i);
                }
                tau::shora::require(
                    pool->group_writable(i) || pool->group_rebuild_status(i).has_value(),
                    tau::shora::errc::read_only,
                    "pool group needs recovery"
                );
            }
            for (const auto& s : sessions)
            {
                if (auto job = s.array->maintenance_status(); job && !job->paused)
                {
                    s.array->step_maintenance();
                }
            }
            if (auto balance = pool->balance_status())
            {
                if (!balance->paused)
                {
                    // Selecting the next zone creates a new foreground fence.
                    std::lock_guard lock(administration);
                    if (pool->step_balance(1024 * 1024, owning_leases()))
                    {
                        std::cout << "pool balance completed" << std::endl;
                    }
                }
            }
            else if (auto job = pool->move_status(); job && !job->paused && pool->step_move(1024 * 1024))
            {
                std::cout << "pool migration completed" << std::endl;
            }
        }
        catch (...)
        {
            failed = true;
            throw;
        }
    }

    void resume()
    {
        ensure(!read_only && !failed, "pool export is read-only or requires reassembly");
        for (std::uint32_t i = 0; i < pool->groups().size(); ++i)
        {
            if (auto job = pool->group_rebuild_status(i))
            {
                pool->pause_group_rebuild(i, job->epoch, false);
            }
        }
        for (const auto& s : sessions)
        {
            if (s.array->maintenance_status())
            {
                s.array->pause_maintenance(false);
            }
        }
        if (auto job = pool->balance_status())
        {
            pool->pause_balance(job->epoch, false);
        }
        else if (pool->move_status())
        {
            pool->pause_move(false);
        }
    }
};

class pool_backend final : public export_backend
{
    std::shared_ptr<pool_session> session_;
    std::shared_ptr<tau::shora::storage_pool> pool_;
    std::shared_ptr<void> lease_;
    std::string volume_;
    ublk_params parameters_{};
    bool read_only_;
    std::uint32_t first_zone_ = 0, zone_count_ = 0;
    std::uint64_t sector_offset_ = 0;

public:
    pool_backend(
        std::string volume,
        std::shared_ptr<pool_session> session,
        std::uint32_t first = 0,
        std::uint32_t count = 0
    )
        : session_(std::move(session))
        , pool_(session_->pool)
        , volume_(std::move(volume))
        , read_only_(session_->read_only)
    {
        using namespace tau::shora;
        lease_ = session_->zoned_leases[volume_].lock();
        if (!lease_)
        {
            lease_ = pool_->acquire_volume(volume_);
            session_->zoned_leases[volume_] = lease_;
        }
        auto groups = pool_->groups();
        auto volumes = pool_->volumes();
        auto found = volumes.find(volume_);
        ensure(found != volumes.end(), "unknown pool export volume");
        auto sector = groups.at(found->second.extents.front().group).block_size;
        auto zones = pool_->report_volume(volume_);
        auto length = checked_mul(zones.front().length, sector / 512);
        require(
            first < zones.size() && (!count || count <= zones.size() - first),
            errc::bounds,
            "pool export range exceeds volume"
        );
        first_zone_ = first;
        zone_count_ = count ? count : static_cast<std::uint32_t>(zones.size() - first);
        sector_offset_ = checked_mul(first_zone_, length);
        ensure(length <= UINT32_MAX, "pool zone exceeds ublk chunk field");
        auto& p = parameters_;
        p.len = sizeof(p);
        p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_ZONED;
        // Retain Linux flush requests for deferred-I/O ordering. Successful
        // writes are already durable, including writes without FUA.
        p.basic.attrs = UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
        p.basic.logical_bs_shift = static_cast<__u8>(std::countr_zero(sector));
        p.basic.physical_bs_shift = p.basic.logical_bs_shift;
        p.basic.io_min_shift = p.basic.logical_bs_shift;
        p.basic.io_opt_shift = 16;
        p.basic.max_sectors = buffer_size / 512;
        p.basic.chunk_sectors = static_cast<__u32>(length);
        p.basic.dev_sectors = checked_mul(zone_count_, length);
        p.zoned.max_zone_append_sectors = buffer_size / 512;
    }

    const std::string& volume() const
    {
        return volume_;
    }

    std::uint32_t first_zone() const
    {
        return first_zone_;
    }

    std::uint32_t zone_count() const
    {
        return zone_count_;
    }

    ublk_params parameters() const override
    {
        return parameters_;
    }

    bool ready(const ublksrv_io_desc& io) override
    {
        if (session_->failed || read_only_)
        {
            return true;
        }
        auto op = io.op_flags & 0xff;
        if (op == UBLK_IO_OP_ZONE_RESET_ALL)
        {
            for (std::uint32_t i = 0; i < zone_count_; ++i)
            {
                if (!pool_->zone_writable(volume_, first_zone_ + i))
                {
                    return false;
                }
            }
        }
        else if (
            io.start_sector < parameters_.basic.dev_sectors
            && (op == UBLK_IO_OP_WRITE || op == UBLK_IO_OP_WRITE_ZEROES || op == UBLK_IO_OP_ZONE_APPEND
                || op == UBLK_IO_OP_ZONE_RESET || op == UBLK_IO_OP_ZONE_OPEN || op == UBLK_IO_OP_ZONE_CLOSE
                || op == UBLK_IO_OP_ZONE_FINISH)
        )
        {
            if (!pool_->zone_writable(volume_, first_zone_ + io.start_sector / parameters_.basic.chunk_sectors))
            {
                return false;
            }
        }
        auto move = pool_->move_status();
        if (!move || move->volume != volume_)
        {
            return true;
        }
        if (op == UBLK_IO_OP_ZONE_RESET_ALL)
        {
            return move->zone < first_zone_ || move->zone - first_zone_ >= zone_count_;
        }
        if (io.start_sector >= parameters_.basic.dev_sectors)
        {
            return true;
        }
        if (op == UBLK_IO_OP_WRITE || op == UBLK_IO_OP_WRITE_ZEROES || op == UBLK_IO_OP_ZONE_APPEND
            || op == UBLK_IO_OP_ZONE_RESET || op == UBLK_IO_OP_ZONE_OPEN || op == UBLK_IO_OP_ZONE_CLOSE
            || op == UBLK_IO_OP_ZONE_FINISH)
        {
            return first_zone_ + io.start_sector / parameters_.basic.chunk_sectors != move->zone;
        }
        return true;
    }

    void maintain() override
    {
        session_->maintain();
    }

    void resume_maintenance() override
    {
        session_->resume();
    }

    int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t& append) override
    {
        using namespace tau::shora;
        std::lock_guard administration(session_->administration);
        if (!ready(io))
        {
            return deferred;
        }
        if (session_->failed)
        {
            return -EIO;
        }
        auto operation = io.op_flags & 0xff;
        if (read_only_ && operation != UBLK_IO_OP_READ && operation != UBLK_IO_OP_REPORT_ZONES
            && operation != UBLK_IO_OP_FLUSH)
        {
            return -EROFS;
        }
        try
        {
            auto op = io.op_flags & 0xff;
            auto position = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tag) << UBLK_TAG_OFF));
            frontend_request request;
            request.volume = volume_;
            request.sectors = io.nr_sectors;
            if (op != UBLK_IO_OP_FLUSH && op != UBLK_IO_OP_ZONE_RESET_ALL)
            {
                require(
                    io.start_sector < parameters_.basic.dev_sectors,
                    errc::bounds,
                    "pool export request exceeds range"
                );
                if (op != UBLK_IO_OP_REPORT_ZONES)
                {
                    require(
                        io.nr_sectors <= parameters_.basic.dev_sectors - io.start_sector,
                        errc::bounds,
                        "pool export request crosses range end"
                    );
                }
                request.sector = checked_add(io.start_sector, sector_offset_);
            }
            if (op == UBLK_IO_OP_REPORT_ZONES)
            {
                request.op = opcode::report;
                request.sectors = 0;
                auto result = dispatch(*pool_, request, lease_);
                std::vector<blk_zone> zones;
                for (std::size_t i = 0; i < std::min<std::size_t>(io.nr_zones, result.zones.size()); ++i)
                {
                    const auto& r = result.zones[i];
                    blk_zone z{};
                    if (r.start_sector - sector_offset_ >= parameters_.basic.dev_sectors)
                    {
                        break;
                    }
                    z.start = r.start_sector - sector_offset_;
                    z.len = r.length_sectors;
                    z.capacity = r.capacity_sectors;
                    z.wp = r.wp_sector - sector_offset_;
                    z.type = BLK_ZONE_TYPE_SEQWRITE_REQ;
                    switch (r.state)
                    {
                        case zone_state::empty:
                            z.cond = BLK_ZONE_COND_EMPTY;
                            break;
                        case zone_state::implicit_open:
                            z.cond = BLK_ZONE_COND_IMP_OPEN;
                            break;
                        case zone_state::explicit_open:
                            z.cond = BLK_ZONE_COND_EXP_OPEN;
                            break;
                        case zone_state::closed:
                            z.cond = BLK_ZONE_COND_CLOSED;
                            break;
                        case zone_state::full:
                            z.cond = BLK_ZONE_COND_FULL;
                            break;
                    }
                    zones.push_back(z);
                }
                return native_backend::copy_to_request(cfd, zones.data(), zones.size() * sizeof(blk_zone), position);
            }
            if (op == UBLK_IO_OP_ZONE_RESET_ALL)
            {
                for (std::uint32_t i = 0; i < zone_count_; ++i)
                {
                    pool_->manage(volume_, first_zone_ + i, zone_op::reset, lease_);
                }
                return 0;
            }
            if (op == UBLK_IO_OP_FLUSH)
            {
                pool_->flush();
                return 0;
            }
            if (op == UBLK_IO_OP_ZONE_OPEN || op == UBLK_IO_OP_ZONE_CLOSE || op == UBLK_IO_OP_ZONE_FINISH
                || op == UBLK_IO_OP_ZONE_RESET)
            {
                require(
                    !io.nr_sectors || io.nr_sectors == parameters_.basic.chunk_sectors,
                    errc::invalid,
                    "unexpected zone command length"
                );
                request.sectors = parameters_.basic.chunk_sectors;
                request.op = op == UBLK_IO_OP_ZONE_OPEN     ? opcode::open
                             : op == UBLK_IO_OP_ZONE_CLOSE  ? opcode::close
                             : op == UBLK_IO_OP_ZONE_FINISH ? opcode::finish
                                                            : opcode::reset;
                dispatch(*pool_, request, lease_);
                return 0;
            }
            require(io.nr_sectors && io.nr_sectors <= buffer_size / 512, errc::bounds, "pool ublk I/O too large");
            if (op == UBLK_IO_OP_READ)
            {
                request.op = opcode::read;
                auto response = dispatch(*pool_, request, lease_);
                return native_backend::copy_to_request(cfd, response.data.data(), response.data.size(), position);
            }
            if (op == UBLK_IO_OP_WRITE_ZEROES)
            {
                request.op = opcode::write_zeroes;
                dispatch(*pool_, request, lease_);
                return static_cast<int>(io.nr_sectors * 512);
            }
            if (op != UBLK_IO_OP_WRITE && op != UBLK_IO_OP_ZONE_APPEND)
            {
                return -EOPNOTSUPP;
            }
            request.op = op == UBLK_IO_OP_WRITE ? opcode::write : opcode::append;
            request.data.resize(io.nr_sectors * 512);
            ssize_t copied;
            do
            {
                copied = pread(cfd, request.data.data(), request.data.size(), position);
            } while (copied < 0 && errno == EINTR);
            if (copied != static_cast<ssize_t>(request.data.size()))
            {
                return -EIO;
            }
            auto response = dispatch(*pool_, request, lease_);
            if (op == UBLK_IO_OP_ZONE_APPEND)
            {
                append = response.append_sector - sector_offset_;
            }
            return static_cast<int>(request.data.size());
        }
        catch (const error& error)
        {
            std::cerr << "pool request: " << error.what() << '\n';
            return native_backend::error_code(error.code);
        }
    }
};

class block_export_backend final : public export_backend
{
    std::unique_ptr<tau::shora::block_volume> block_;
    bool read_only_;
    bool deferred_ = false, failed_ = false;
    std::uint64_t gc_steps_ = 0, gc_copies_ = 0, gc_reclaimed_ = 0, deferred_requests_ = 0;
    std::shared_ptr<pool_session> pool_session_;
    std::optional<unsigned> read_depth_;
    std::shared_ptr<tau::shora::lab::native_write_buffer> realtime_buffer_;

public:
    block_export_backend(
        const std::string& volume,
        std::shared_ptr<tau::shora::stripe_array> array,
        bool read_only = false,
        std::optional<unsigned> read_depth = {}
    )
        : read_only_(read_only)
        , read_depth_(read_depth)
    {
        block_ = std::make_unique<tau::shora::block_volume>(std::move(array), volume);
        block_->set_map_cache_pages(tau::shora::paged_index::max_cache_pages);
        ensure(read_only_ || block_->writable(), "block export requires every member exclusively writable");
    }

    block_export_backend(
        const std::string& volume,
        std::shared_ptr<pool_session> session,
        std::optional<unsigned> read_depth = {}
    )
        : read_only_(session->read_only)
        , pool_session_(std::move(session))
        , read_depth_(read_depth)
    {
        block_ = std::make_unique<tau::shora::block_volume>(pool_session_->pool, volume);
        block_->set_map_cache_pages(tau::shora::paged_index::max_cache_pages);
        ensure(read_only_ || block_->writable(), "pool block export requires writable backing groups and catalog");
    }

private:
    unsigned queue_depth() const override
    {
        return read_depth_.value_or(32);
    }

    std::optional<tau::shora::lab::read_workers> read_workers_;
    std::uint64_t joined_writes_ = 0, parallel_reads_ = 0;

public:
    std::vector<int> batch(int cfd, std::span<const unsigned> tags, const ublksrv_io_desc* desc) override
    {
        using namespace tau::shora;
        if (tags.size() < 2 || (realtime_buffer_ && (desc[tags.front()].op_flags & UBLK_IO_F_FUA)))
        {
            return {};
        }
        std::unique_lock<std::mutex> administration;
        if (pool_session_)
        {
            administration = std::unique_lock(pool_session_->administration);
        }
        if (failed_ || (pool_session_ && pool_session_->failed))
        {
            return {};
        }
        const auto& first = desc[tags.front()];
        const auto op = first.op_flags & 0xff;
        if (op != UBLK_IO_OP_READ && (op != UBLK_IO_OP_WRITE || read_only_ || !ready(first)))
        {
            return {};
        }
        std::size_t n = 0, sectors = 0;
        std::vector<std::size_t> write_order;
        if (op == UBLK_IO_OP_WRITE)
        {
            write_order = lab::plan_block_writes(
                tags,
                desc,
                block_->io_limit_blocks(),
                block_->join_limit_blocks(),
                block_volume::max_scattered_blocks,
                bool(realtime_buffer_)
            );
            n = write_order.size();
            for (auto index : write_order)
            {
                sectors += desc[tags[index]].nr_sectors;
            }
        }
        else
        {
            for (auto tag : tags)
            {
                const auto& io = desc[tag];
                if ((io.op_flags & 0xff) != op || io.start_sector % 8 || io.nr_sectors != 8 || n == queue_depth())
                {
                    break;
                }
                ++n;
            }
        }
        if (n < 2)
        {
            return {};
        }
        auto position = [&](std::size_t i)
        { return static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tags[i]) << UBLK_TAG_OFF)); };
        std::vector<int> result(n);
        try
        {
            if (op == UBLK_IO_OP_READ)
            {
                if (!read_workers_)
                {
                    try
                    {
                        read_workers_.emplace(queue_depth());
                    }
                    catch (const std::system_error&)
                    {
                        return {};
                    }
                }
                std::vector<lab::read_workers::read_function> reads;
                reads.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    reads.push_back(block_->prepare_read(desc[tags[i]].start_sector / 8));
                }
                result = native_backend::complete_reads(*read_workers_, reads, cfd, tags);
                parallel_reads_ += n;
            }
            else
            {
                byte_buffer bytes(sectors * 512);
                std::vector<std::uint64_t> addresses;
                const auto start = desc[tags[write_order.front()]].start_sector;
                const auto& last = desc[tags[write_order.back()]];
                const bool contiguous = last.start_sector + last.nr_sectors - start == sectors;
                if (!contiguous)
                {
                    addresses.reserve(sectors / 8);
                }
                std::size_t at = 0;
                for (auto i : write_order)
                {
                    auto length = desc[tags[i]].nr_sectors * 512;
                    ssize_t copied;
                    do
                    {
                        copied = pread(cfd, bytes.data() + at, length, position(i));
                    } while (copied < 0 && errno == EINTR);
                    if (copied != length)
                    {
                        return {};
                    }
                    if (!contiguous)
                    {
                        for (unsigned j = 0; j < desc[tags[i]].nr_sectors / 8; ++j)
                        {
                            addresses.push_back(desc[tags[i]].start_sector / 8 + j);
                        }
                    }
                    at += length;
                    result[i] = length;
                }
                if (!block_->try_join_write(start / 8, bytes, addresses))
                {
                    return {};
                }
                joined_writes_ += n;
            }
        }
        catch (const error& e)
        {
            std::fill(result.begin(), result.end(), native_backend::error_code(e.code));
        }
        return result;
    }

    ~block_export_backend() override
    {
        std::cout << "block_batch joined_writes=" << joined_writes_ << " parallel_reads=" << parallel_reads_
                  << std::endl;
        std::cout << "block_gc steps=" << gc_steps_ << " copies=" << gc_copies_ << " reclaimed=" << gc_reclaimed_
                  << " deferrals=" << deferred_requests_ << std::endl;
    }

    bool ready(const ublksrv_io_desc& io) override
    {
        if (!pool_session_ || pool_session_->failed || failed_ || read_only_)
        {
            return true;
        }
        auto op = io.op_flags & 0xff;
        return (op != UBLK_IO_OP_WRITE && op != UBLK_IO_OP_WRITE_ZEROES && op != UBLK_IO_OP_DISCARD)
               || block_->writable();
    }

    bool poll() override
    {
        std::unique_lock<std::mutex> administration;
        if (pool_session_)
        {
            administration = std::unique_lock(pool_session_->administration);
        }
        if (!deferred_ || failed_ || read_only_ || (pool_session_ && (pool_session_->failed || !block_->writable())))
        {
            return false;
        }
        deferred_ = false;
        try
        {
            auto step = block_->step_gc(256, 1);
            ++gc_steps_;
            gc_copies_ += step.copied;
            gc_reclaimed_ += step.reclaimed;
        }
        catch (const std::exception& error)
        {
            std::cerr << "block GC stopped; reassembly required: " << error.what() << std::endl;
            failed_ = true;
            if (pool_session_)
            {
                pool_session_->failed = true;
            }
        }
        return true;
    }

    bool conflicts(const ublksrv_io_desc& earlier, const ublksrv_io_desc& later) const override
    {
        return tau::shora::lab::block_conflicts(earlier, later);
    }

    int defer()
    {
        deferred_ = true;
        ++deferred_requests_;
        return export_backend::deferred;
    }

    void set_realtime_buffer(std::shared_ptr<tau::shora::lab::native_write_buffer> buffer)
    {
        realtime_buffer_ = std::move(buffer);
    }

    void set_cache(std::shared_ptr<tau::shora::record_cache> cache)
    {
        block_->set_cache(std::move(cache));
    }

    void maintain() override
    {
        if (pool_session_)
        {
            pool_session_->maintain();
            return;
        }
        if (read_only_)
        {
            return;
        }
        if (auto job = block_->rebuild_status(); job && !job->paused && block_->step_rebuild())
        {
            std::cout << "native member rebuild completed" << std::endl;
        }
        if (auto job = block_->maintenance_status(); job && !job->paused && block_->step_maintenance())
        {
            std::cout << "native maintenance completed" << std::endl;
        }
    }

    void resume_maintenance() override
    {
        if (pool_session_)
        {
            pool_session_->resume();
            return;
        }
        ensure(!read_only_, "read-only export cannot resume rebuilding");
        if (block_->rebuild_status())
        {
            block_->pause_rebuild(false);
        }
        if (block_->maintenance_status())
        {
            block_->pause_maintenance(false);
        }
    }

    ublk_params parameters() const override
    {
        ublk_params p{};
        p.len = sizeof(p);
        p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_DISCARD;
        p.basic.attrs =
            UBLK_ATTR_FUA | (realtime_buffer_ ? UBLK_ATTR_VOLATILE_CACHE : 0) | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
        p.basic.logical_bs_shift = 12;
        p.basic.physical_bs_shift = 12;
        p.basic.io_min_shift = 12;
        p.basic.io_opt_shift = 12;
        p.basic.max_sectors = block_->io_limit_blocks() * 8;
        p.basic.dev_sectors = block_->blocks() * 8;
        p.discard.discard_granularity = 4096;
        p.discard.max_discard_sectors = buffer_size / 512;
        p.discard.max_write_zeroes_sectors = buffer_size / 512;
        p.discard.max_discard_segments = 1;
        return p;
    }

    int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t&) override
    {
        using namespace tau::shora;
        std::unique_lock<std::mutex> administration;
        if (pool_session_)
        {
            administration = std::unique_lock(pool_session_->administration);
        }
        if (!ready(io))
        {
            return export_backend::deferred;
        }
        if (failed_ || (pool_session_ && pool_session_->failed))
        {
            return -EIO;
        }
        try
        {
            auto op = io.op_flags & 0xff;
            if (realtime_buffer_ && (op == UBLK_IO_OP_FLUSH || (io.op_flags & UBLK_IO_F_FUA)))
            {
                realtime_buffer_->flush();
            }
            if (op == UBLK_IO_OP_FLUSH)
            {
                block_->flush();
                return 0;
            }
            require(
                io.start_sector % 8 == 0 && io.nr_sectors && io.nr_sectors % 8 == 0
                    && io.nr_sectors <= block_->io_limit_blocks() * 8,
                errc::bounds,
                "unaligned or oversized block request"
            );
            auto lba = io.start_sector / 8;
            auto count = io.nr_sectors / 8;
            auto position = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (std::uint64_t(tag) << UBLK_TAG_OFF));
            if (op == UBLK_IO_OP_READ)
            {
                auto bytes = count == 1 ? block_->prepare_read(lba)() : block_->read(lba, count);
                return native_backend::copy_to_request(cfd, bytes.data(), bytes.size(), position);
            }
            if (op == UBLK_IO_OP_DISCARD || op == UBLK_IO_OP_WRITE_ZEROES)
            {
                if (!block_->try_discard(lba, count))
                {
                    return defer();
                }
            }
            else if (op == UBLK_IO_OP_WRITE)
            {
                byte_buffer bytes(io.nr_sectors * 512);
                ssize_t n;
                do
                {
                    n = pread(cfd, bytes.data(), bytes.size(), position);
                } while (n < 0 && errno == EINTR);
                if (n != static_cast<ssize_t>(bytes.size()))
                {
                    return -EIO;
                }
                if (!block_->try_write(lba, bytes))
                {
                    return defer();
                }
            }
            else
            {
                return -EOPNOTSUPP;
            }
            return static_cast<int>(io.nr_sectors * 512);
        }
        catch (const error& e)
        {
            return native_backend::error_code(e.code);
        }
    }
};

bool confirmed_dead(const ublksrv_ctrl_dev_info& prior)
{
    bool exited = prior.ublksrv_pid < 0 || (prior.ublksrv_pid > 0 && kill(prior.ublksrv_pid, 0) < 0 && errno == ESRCH);
    return prior.state == UBLK_S_DEV_DEAD && prior.owner_uid == geteuid() && exited;
}

// Own only registrations this instance successfully added. Construction of all
// backends precedes registration, and partial startup unwinds through this owner.
class ublk_export
{
    io_ring& control_ring_;
    int control_fd_;
    unsigned id_;
    bool persistent_, added_ = false;
    file_descriptor character_;
    std::atomic<bool> stop_{false}, failed_{false};
    std::atomic<bool> started_{false};
    std::thread worker_;
    std::unique_ptr<export_backend> backend_;

public:
    ublk_export(io_ring& ring, int fd, unsigned id, bool persistent, std::unique_ptr<export_backend> backend)
        : control_ring_(ring)
        , control_fd_(fd)
        , id_(id)
        , persistent_(persistent)
        , backend_(std::move(backend))
    {
    }

    ublk_export(const ublk_export&) = delete;

    ~ublk_export()
    {
        cleanup();
    }

    export_backend& backend()
    {
        return *backend_;
    }

    unsigned id() const
    {
        return id_;
    }

    bool failed() const
    {
        return failed_;
    }

    void start(__u64 features, bool probe_grow)
    {
        auto p = backend_->parameters();
        auto required = UBLK_F_USER_COPY | ((p.types & UBLK_PARAM_TYPE_ZONED) ? UBLK_F_ZONED : 0ULL);
        ensure((features & required) == required, "required user-copy/zoned features unavailable");
        ublksrv_ctrl_dev_info info{};
        info.dev_id = id_;
        info.nr_hw_queues = 1;
        info.ublksrv_pid = getpid();
        info.ublksrv_flags = persistent_ ? native_server_marker : 0;
        const auto depth = backend_->queue_depth();
        info.queue_depth = depth;
        info.max_io_buf_bytes = p.basic.max_sectors * 512;
        info.flags = required | UBLK_F_CMD_IOCTL_ENCODE;
        if (probe_grow)
        {
            ensure(features & update_size_feature, "direct growth feature is absent");
            info.flags |= update_size_feature;
        }
        auto result = admin(control_ring_, control_fd_, UBLK_U_CMD_ADD_DEV, id_, &info, sizeof(info));
        if (result < 0 && persistent_)
        {
            ublksrv_ctrl_dev_info prior{};
            if (admin(control_ring_, control_fd_, UBLK_U_CMD_GET_DEV_INFO, id_, &prior, sizeof(prior)) == 0
                && confirmed_dead(prior) && prior.ublksrv_flags == native_server_marker)
            {
                std::cout << "removing stopped native ublk registration " << id_ << std::endl;
                ensure(
                    admin(control_ring_, control_fd_, UBLK_U_CMD_DEL_DEV, id_) == 0,
                    "remove stopped native device failed"
                );
                result = admin(control_ring_, control_fd_, UBLK_U_CMD_ADD_DEV, id_, &info, sizeof(info));
            }
        }
        if (result < 0)
        {
            throw std::runtime_error("add device failed: " + std::to_string(result));
        }
        added_ = true;
        auto path = "/dev/ublkc" + std::to_string(id_);
        for (int tries = 0; tries < 100 && character_.fd < 0; ++tries)
        {
            character_.fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
            if (character_.fd < 0)
            {
                usleep(10000);
            }
        }
        ensure(character_.fd >= 0, "cannot open ublk character device");
        ensure(
            admin(control_ring_, control_fd_, UBLK_U_CMD_SET_PARAMS, id_, &p, sizeof(p)) == 0,
            "set device parameters failed"
        );
        auto ready = std::make_shared<std::promise<void>>();
        auto future = ready->get_future();
        worker_ = std::thread(
            [this, ready, depth]
            {
                bool initialized = false;
                void* mapping = MAP_FAILED;
                try
                {
                    io_ring queue;
                    mapping = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, character_.fd, UBLKSRV_CMD_BUF_OFFSET);
                    ensure(mapping != MAP_FAILED, "descriptor mmap failed");
                    auto* descriptors = static_cast<const ublksrv_io_desc*>(mapping);
                    for (unsigned tag = 0; tag < depth; ++tag)
                    {
                        submit(queue, character_.fd, tag, false);
                    }
                    ensure(io_uring_submit(&queue.ring) == static_cast<int>(depth), "initial fetch submission failed");
                    ready->set_value();
                    initialized = true;
                    std::vector<unsigned> pending;
                    // Keep serving owned tags during STOP_DEV: the kernel waits
                    // for them before it cancels outstanding fetches.
                    while (true)
                    {
                        bool progress = !stop_ && backend_->poll();
                        while (!stop_ && pending.size() >= 2)
                        {
                            const auto results = backend_->batch(character_.fd, pending, descriptors);
                            if (results.empty())
                            {
                                break;
                            }
                            for (std::size_t i = 0; i < results.size(); ++i)
                            {
                                submit(queue, character_.fd, pending[i], true, results[i], 0);
                            }
                            pending.erase(pending.begin(), pending.begin() + results.size());
                            ensure(io_uring_submit(&queue.ring) >= 0, "batch completion submission failed");
                        }
                        bool submitted = tau::shora::lab::drain_pending(
                            pending,
                            descriptors,
                            [&] { return bool(stop_); },
                            [&](const auto& io) { return backend_->ready(io); },
                            [&](const auto& before, const auto& after) { return backend_->conflicts(before, after); },
                            [&](unsigned tag, const auto& io)
                            {
                                tau::shora::lab::completion out;
                                out.result = backend_->process(character_.fd, tag, io, out.append);
                                return out;
                            },
                            [&](unsigned tag, const auto& io, const auto& out)
                            {
                                if (out.result < 0)
                                {
                                    std::cerr << "I/O error: device=" << id_ << " op=" << (io.op_flags & 0xff)
                                              << " sector=" << io.start_sector << " sectors=" << io.nr_sectors
                                              << " result=" << out.result << '\n';
                                }
                                submit(queue, character_.fd, tag, true, out.result, out.append);
                            }
                        );
                        if (submitted)
                        {
                            ensure(io_uring_submit(&queue.ring) >= 0, "completion submission failed");
                        }
                        __kernel_timespec timeout{0, progress ? 1000000 : 100000000};
                        io_uring_cqe* cqe = nullptr;
                        int ret = io_uring_wait_cqe_timeout(&queue.ring, &cqe, &timeout);
                        if (ret == -ETIME || ret == -EINTR)
                        {
                            continue;
                        }
                        ensure(ret == 0, "I/O wait failed");
                        bool aborted = false;
                        do
                        {
                            auto tag = static_cast<unsigned>(cqe->user_data);
                            auto result = cqe->res;
                            io_uring_cqe_seen(&queue.ring, cqe);
                            if (result == UBLK_IO_RES_ABORT)
                            {
                                aborted = true;
                                break;
                            }
                            ensure(
                                result == UBLK_IO_RES_OK && tag < depth
                                    && std::find(pending.begin(), pending.end(), tag) == pending.end(),
                                "unexpected fetch completion"
                            );
                            pending.push_back(tag);
                        } while (io_uring_peek_cqe(&queue.ring, &cqe) == 0);
                        if (aborted)
                        {
                            if (!stop_)
                            {
                                failed_ = true;
                            }
                            break;
                        }
                    }
                }
                catch (const std::exception& error)
                {
                    if (!initialized)
                    {
                        ready->set_exception(std::current_exception());
                    }
                    else
                    {
                        std::cerr << "ublk worker failed: " << error.what() << '\n';
                        failed_ = true;
                    }
                }
                if (mapping != MAP_FAILED)
                {
                    munmap(mapping, 4096);
                }
                if (started_ && !stop_)
                {
                    stopped = 1;
                }
            }
        );
        future.get();
        ensure(
            admin(control_ring_, control_fd_, UBLK_U_CMD_START_DEV, id_, nullptr, 0, getpid()) == 0,
            "start device failed"
        );
        started_ = true;
    }

    void announce() const
    {
        std::cout << "/dev/ublkb" << id_
                  << (persistent_ ? " ready; persistent native file members" : " ready; VOLATILE M0 LAB ONLY")
                  << "; pid=" << getpid() << std::endl;
    }

    void stop() noexcept
    {
        if (!added_ || stop_.exchange(true))
        {
            return;
        }
        try
        {
            (void)admin(control_ring_, control_fd_, UBLK_U_CMD_STOP_DEV, id_);
        }
        catch (const std::exception& error)
        {
            std::cerr << "stop device " << id_ << ": " << error.what() << '\n';
        }
    }

    void cleanup() noexcept
    {
        stop();
        if (worker_.joinable())
        {
            worker_.join();
        }
        if (character_.fd >= 0)
        {
            close(character_.fd);
            character_.fd = -1;
        }
        if (added_)
        {
            try
            {
                if (admin(control_ring_, control_fd_, UBLK_U_CMD_DEL_DEV, id_) < 0)
                {
                    std::cerr << "delete device failed: " << id_ << '\n';
                }
            }
            catch (const std::exception& error)
            {
                std::cerr << "delete device " << id_ << ": " << error.what() << '\n';
            }
            added_ = false;
        }
    }
};

#include "pool_control.hpp"
} // namespace

int main(int argc, char** argv)
{
    try
    {
        ensure(
            argc >= 3 && std::string(argv[1]) == "--disposable-vm",
            "usage: shora_ublk_lab --disposable-vm DEVICE_ID [--cache-file PATH] [--control SOCKET] [--range FIRST "
            "COUNT] [--read-depth 1..32] [--native-write-cache [--verify-on-read [--native-batch-mib 1..256]]] "
            "[--probe-grow | --delete-dead | --pool VOLUME GROUPS | --pool-read-only VOLUME GROUPS | --pool-block "
            "VOLUME GROUPS | --pool-block-read-only VOLUME GROUPS | --pool-xfs DATA METADATA GROUPS | "
            "--pool-xfs-read-only DATA METADATA GROUPS | --native VOLUME FILE... | --block VOLUME FILE... | --xfs "
            "DATA_VOLUME METADATA_VOLUME FILE... | --xfs-read-only DATA_VOLUME METADATA_VOLUME FILE...]"
        );
        std::string cache_path, control_path;
        std::optional<std::pair<std::uint32_t, std::uint32_t>> range;
        std::optional<unsigned> read_depth;
        bool buffered = false;
        auto verification = tau::shora::stripe_verification::on_commit;
        std::optional<unsigned> batch_mib;
        while (argc > 3)
        {
            std::string option = argv[3];
            int consumed = 0;
            if (option == "--cache-file" || option == "--control")
            {
                ensure(argc >= 6, "option requires a path and an export mode");
                auto& path = option == "--control" ? control_path : cache_path;
                ensure(path.empty(), "duplicate export option");
                path = argv[4];
                consumed = 2;
            }
            else if (option == "--native-write-cache")
            {
                ensure(!buffered, "duplicate --native-write-cache");
                buffered = true;
                consumed = 1;
            }
            else if (option == "--verify-on-read")
            {
                ensure(verification == tau::shora::stripe_verification::on_commit, "duplicate --verify-on-read");
                verification = tau::shora::stripe_verification::on_read;
                consumed = 1;
            }
            else if (option == "--native-batch-mib")
            {
                ensure(argc >= 6 && !batch_mib, "--native-batch-mib requires one size in MiB");
                batch_mib = control_small(argv[4]);
                ensure(*batch_mib >= 1 && *batch_mib <= 256, "native batch must be 1..256 MiB");
                consumed = 2;
            }
            else if (option == "--read-depth")
            {
                ensure(argc >= 6 && !read_depth, "--read-depth requires one queue depth");
                read_depth = control_small(argv[4]);
                ensure(*read_depth >= 1 && *read_depth <= 32, "read depth must be 1..32");
                consumed = 2;
            }
            else if (option == "--range")
            {
                ensure(argc >= 7 && !range, "range requires FIRST COUNT and an export mode");
                range = {{control_small(argv[4]), control_small(argv[5])}};
                ensure(range->second, "range count must be positive");
                consumed = 3;
            }
            else
            {
                break;
            }
            for (int i = 3; i + consumed <= argc; ++i)
            {
                argv[i] = argv[i + consumed];
            }
            argc -= consumed;
        }
        auto mode = argc > 3 ? std::string(argv[3]) : std::string{};
        bool pool_pair = argc >= 6 && (mode == "--pool-xfs" || mode == "--pool-xfs-read-only");
        bool pool_block = mode == "--pool-block" || mode == "--pool-block-read-only";
        bool pool_mode = argc >= 6 && (mode == "--pool" || mode == "--pool-read-only" || pool_pair || pool_block);
        bool read_only = argc >= 6
                         && (mode == "--xfs-read-only" || mode == "--pool-read-only" || mode == "--pool-xfs-read-only"
                             || mode == "--pool-block-read-only");
        bool paired = pool_pair || (read_only && !pool_mode) || (argc >= 8 && std::string(argv[3]) == "--xfs");
        bool block = argc >= 7 && std::string(argv[3]) == "--block";
        bool persistent = pool_mode || paired || block || (argc >= 7 && std::string(argv[3]) == "--native");
        ensure(control_path.empty() || pool_mode, "control socket requires a pool export");
        ensure(
            verification == tau::shora::stripe_verification::on_commit || buffered,
            "--verify-on-read requires --native-write-cache"
        );
        ensure(
            !batch_mib || verification == tau::shora::stripe_verification::on_read,
            "--native-batch-mib requires --verify-on-read"
        );
        ensure(
            !buffered || (mode == "--xfs" || mode == "--native"),
            "--native-write-cache requires a writable native export"
        );
        ensure(!read_depth || pool_block || block, "--read-depth requires a conventional block export");
        ensure(!range || (pool_mode && !pool_block), "range requires a zoned pool export");
        ensure(cache_path.empty() || block || paired || pool_block, "cache requires a conventional block export");
        bool delete_dead = argc == 4 && std::string(argv[3]) == "--delete-dead";
        bool probe_grow = argc == 4 && !delete_dead;
        ensure(persistent || argc == 3 || probe_grow || delete_dead, "invalid backend arguments");
        ensure(!probe_grow || std::string(argv[3]) == "--probe-grow", "unknown lab option");
        std::ifstream marker("/etc/taushora-disposable-vm"), vendor("/sys/class/dmi/id/sys_vendor");
        std::string name;
        std::getline(vendor, name);
        ensure(geteuid() == 0 && marker.good() && name == "QEMU", "requires the designated disposable QEMU VM");
        std::size_t used = 0;
        auto id = std::stoul(argv[2], &used);
        ensure(
            used == std::strlen(argv[2]) && id >= 20 && id <= (paired ? 30U : 31U),
            "lab device IDs must be 20..31, including the paired ID"
        );
        file_descriptor control{open("/dev/ublk-control", O_RDWR | O_CLOEXEC)};
        ensure(control.fd >= 0, "cannot open ublk control");
        // Queue workers inherit this flag. They must be able to drain the
        // exported filesystem's writeback while writing its backing files.
        if (!delete_dead && prctl(PR_SET_IO_FLUSHER, 1L, 0L, 0L, 0L) < 0)
        {
            throw std::system_error(errno, std::generic_category(), "set ublk I/O flusher (requires CAP_SYS_RESOURCE)");
        }
        io_ring ctrl;
        if (delete_dead)
        {
            ublksrv_ctrl_dev_info prior{};
            ensure(
                admin(ctrl, control.fd, UBLK_U_CMD_GET_DEV_INFO, static_cast<unsigned>(id), &prior, sizeof(prior)) == 0
                    && confirmed_dead(prior),
                "refusing to remove a live, initializing, quiesced or foreign device"
            );
            ensure(
                admin(ctrl, control.fd, UBLK_U_CMD_DEL_DEV, static_cast<unsigned>(id)) == 0,
                "delete dead device failed"
            );
            return 0;
        }
        std::vector<std::unique_ptr<export_backend>> backends;
        std::shared_ptr<pool_session> managed_pool;
        if (pool_mode)
        {
            std::vector<native_session> sessions;
            for (int i = pool_pair ? 6 : 5; i < argc;)
            {
                std::vector<std::string> paths;
                while (i < argc && std::string(argv[i]) != "--group")
                {
                    paths.emplace_back(argv[i++]);
                }
                ensure(!paths.empty(), "empty pool member group");
                sessions.push_back(open_native(paths, read_only));
                if (i < argc)
                {
                    ++i;
                    ensure(i < argc, "empty final pool member group");
                }
            }
            auto session = std::make_shared<pool_session>(std::move(sessions), read_only, pool_block);
            managed_pool = session;
            if (pool_pair)
            {
                ensure(std::string(argv[4]) != argv[5], "pool data and metadata must use different volumes");
                backends.push_back(
                    std::make_unique<pool_backend>(
                        argv[4],
                        session,
                        range ? range->first : 0,
                        range ? range->second : 0
                    )
                );
                backends.push_back(std::make_unique<block_export_backend>(argv[5], session));
            }
            else if (pool_block)
            {
                backends.push_back(std::make_unique<block_export_backend>(argv[4], session, read_depth));
            }
            else
            {
                backends.push_back(
                    std::make_unique<pool_backend>(
                        argv[4],
                        session,
                        range ? range->first : 0,
                        range ? range->second : 0
                    )
                );
            }
        }
        else if (persistent)
        {
            std::vector<std::string> paths;
            for (int i = paired ? 6 : 5; i < argc; ++i)
            {
                paths.emplace_back(argv[i]);
            }
            auto session = open_native(paths, read_only);
            if (block)
            {
                backends.push_back(std::make_unique<block_export_backend>(argv[4], session.array, false, read_depth));
            }
            else
            {
                ensure(
                    !paired || std::string(argv[4]) != argv[5],
                    "XFS data and metadata must use different native volumes"
                );
                // Conservatively reserve every non-data logical zone for other
                // uses. Unlimited file geometry remains unlimited; finite
                // geometry fails closed if no data-export budget remains.
                auto reserved =
                    paired ? session.array->report_zones().size() - session.array->report_volume(argv[4]).size() : 0;
                auto data = std::make_unique<native_backend>(
                    argv[4],
                    session,
                    static_cast<std::uint32_t>(reserved),
                    read_only,
                    buffered,
                    verification,
                    batch_mib.value_or(64)
                );
                auto write_buffer = data->write_buffer();
                backends.push_back(std::move(data));
                if (paired)
                {
                    auto metadata = std::make_unique<block_export_backend>(argv[5], session.array, read_only);
                    metadata->set_realtime_buffer(std::move(write_buffer));
                    backends.push_back(std::move(metadata));
                }
            }
        }
        else
        {
            backends.push_back(std::make_unique<volatile_backend>());
        }
        std::shared_ptr<tau::shora::record_cache> cache;
        if (!cache_path.empty())
        {
            try
            {
                cache = tau::shora::record_cache::open(tau::shora::file_device::open(cache_path, true));
                for (auto& backend : backends)
                {
                    if (auto* block_backend = dynamic_cast<block_export_backend*>(backend.get()))
                    {
                        block_backend->set_cache(cache);
                    }
                }
                std::cout << "cache_mode=disposable-write-through cache_slots=" << cache->stats().slots << std::endl;
            }
            catch (const tau::shora::error& error)
            {
                std::cerr << "optional cache disabled: " << error.what() << std::endl;
                cache.reset();
            }
            catch (const std::bad_alloc&)
            {
                std::cerr << "optional cache disabled: allocation failed" << std::endl;
                cache.reset();
            }
        }
        __u64 features = 0;
        ensure(
            admin(ctrl, control.fd, UBLK_U_CMD_GET_FEATURES, UINT32_MAX, &features, sizeof(features)) == 0,
            "feature negotiation failed"
        );
        std::cout << "negotiated_features=" << features << std::endl;
        std::signal(SIGTERM, signal_stop);
        std::signal(SIGINT, signal_stop);
        std::signal(SIGUSR1, signal_grow);
        std::signal(SIGUSR2, signal_resume);
        std::vector<std::unique_ptr<ublk_export>> exports;
        try
        {
            for (auto& backend : backends)
            {
                exports.push_back(
                    std::make_unique<ublk_export>(
                        ctrl,
                        control.fd,
                        static_cast<unsigned>(id + exports.size()),
                        persistent,
                        std::move(backend)
                    )
                );
                exports.back()->start(features, probe_grow);
                ensure(!stopped, "export startup interrupted");
            }
            for (const auto& device : exports)
            {
                device->announce();
            }
            if (paired)
            {
                std::cout << "paired native/block exports ready; pid=" << getpid() << std::endl;
            }
            std::unique_ptr<tau::shora::control_server> control_server;
            if (!control_path.empty())
            {
                control_server = std::make_unique<tau::shora::control_server>(
                    control_path,
                    [&](const auto& args)
                    {
                        return pool_control_command(
                            args,
                            *managed_pool,
                            managed_pool,
                            exports,
                            ctrl,
                            control.fd,
                            features
                        );
                    }
                );
                std::cout << "control_socket=" << control_path << std::endl;
            }
            auto& maintenance = exports.front()->backend();
            bool maintenance_failed = false;
            while (!stopped)
            {
                if (control_server)
                {
                    control_server->poll();
                }
                for (const auto& device : exports)
                {
                    if (device->failed())
                    {
                        stopped = 1;
                    }
                }
                if (resume_requested.exchange(0))
                {
                    try
                    {
                        maintenance.resume_maintenance();
                        maintenance_failed = false;
                    }
                    catch (const std::exception& error)
                    {
                        std::cerr << "cannot resume rebuild: " << error.what() << std::endl;
                        maintenance_failed = true;
                    }
                }
                if (!maintenance_failed)
                {
                    try
                    {
                        maintenance.maintain();
                    }
                    catch (const std::exception& error)
                    {
                        std::cerr << "background maintenance stopped; reassembly required: " << error.what()
                                  << std::endl;
                        maintenance_failed = true;
                    }
                }
                if (grow_requested.exchange(0))
                {
                    if (probe_grow)
                    {
                        maintenance.grow();
                        auto result = admin(
                            ctrl,
                            control.fd,
                            update_size_command,
                            static_cast<unsigned>(id),
                            nullptr,
                            0,
                            total_sectors * 2
                        );
                        std::cout << "direct_grow_result=" << result << std::endl;
                        probe_grow = false;
                    }
                    else
                    {
                        std::cout << "direct growth not enabled or already attempted" << std::endl;
                    }
                }
                usleep(100000);
            }
        }
        catch (...)
        {
            for (auto& device : exports)
            {
                device->stop();
            }
            throw;
        }
        for (auto& device : exports)
        {
            device->stop();
        }
        for (auto& device : exports)
        {
            device->cleanup();
        }
        for (const auto& device : exports)
        {
            device->backend().finish();
        }
        for (const auto& device : exports)
        {
            ensure(!device->failed(), "ublk worker terminated unexpectedly");
        }
        if (cache)
        {
            auto s = cache->stats();
            std::cout << "cache_stats hits=" << s.hits << " misses=" << s.misses << " writes=" << s.writes
                      << " corrupt=" << s.corrupt << " errors=" << s.errors << " enabled=" << s.enabled << std::endl;
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "ublk lab: " << e.what() << '\n';
        return 1;
    }
}
