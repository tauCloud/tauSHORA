#pragma once
// Volatile in-memory zoned backend for frontend experiments.
#include "export_backend.hpp"

#include <utility>

namespace tau::shora::lab
{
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

    ~volatile_backend() override
    {
        std::cout << "zone_append_requests=" << append_requests_ << '\n';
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
        std::scoped_lock lock(mutex_);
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
        std::scoped_lock lock(mutex_);
        unsigned op = io.op_flags & 0xff;
        auto start = io.start_sector;
        auto count = io.nr_sectors;
        if (op == UBLK_IO_OP_ZONE_APPEND)
        {
            ++append_requests_;
        }
        auto position = static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tag) << UBLK_TAG_OFF));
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
            return std::cmp_equal(done, bytes) ? static_cast<int>(bytes) : -EIO;
        }
        if (op == UBLK_IO_OP_ZONE_RESET_ALL)
        {
            if (fallocate(data_.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, static_cast<off_t>(capacity_ * 512)))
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
                if (fallocate(
                        data_.fd,
                        FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        static_cast<off_t>(z.start * 512),
                        static_cast<off_t>(z.len * 512)
                    ))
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
        std::vector<std::uint8_t> buffer(static_cast<std::size_t>(count) * 512);
        if (op == UBLK_IO_OP_READ)
        {
            auto n = pread(data_.fd, buffer.data(), buffer.size(), static_cast<off_t>(start * 512));
            if (std::cmp_not_equal(n, buffer.size()))
            {
                return -EIO;
            }
            n = pwrite(cfd, buffer.data(), buffer.size(), position);
            return std::cmp_equal(n, buffer.size()) ? static_cast<int>(n) : -EIO;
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
                      << " condition=" << static_cast<unsigned>(z.cond) << '\n';
            return -EIO;
        }
        auto n = pread(cfd, buffer.data(), buffer.size(), position);
        if (std::cmp_not_equal(n, buffer.size()))
        {
            return -EIO;
        }
        n = pwrite(data_.fd, buffer.data(), buffer.size(), static_cast<off_t>(start * 512));
        if (std::cmp_not_equal(n, buffer.size()))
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
} // namespace tau::shora::lab
