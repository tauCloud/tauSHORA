#pragma once
// Native zoned array export over file or Linux members.
#include "export_backend.hpp"

#include <utility>

namespace tau::shora::lab
{
struct native_session
{
    std::shared_ptr<tau::shora::stripe_array> array;
    tau::shora::physical_geometry geometry;
};

inline native_session open_native(const std::vector<std::string>& paths, bool read_only = false)
{
    using namespace tau::shora;
    auto members = open_zoned_members(paths, !read_only);
    auto store = checkpoint_store::assemble(members.metadata, !read_only);
    if (!read_only && (!store.healthy() || store.maintenance()))
    {
        std::cout << "recovering incomplete metadata publication" << '\n';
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
        return std::cmp_equal(result, length) ? static_cast<int>(result) : -EIO;
    }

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
                static_cast<std::size_t>(batch_mib) << 20
            );
        }
        auto zones = array_->report_volume(volume_);
        auto factor = array_->block_size() / 512;
        auto& p = parameters_;
        p.len = sizeof(p);
        p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_ZONED;
        // A native write completes before it is durable (RFC 0023 2.7): the cache is volatile except in
        // the D8 build, where every write is FUA.
        p.basic.attrs = UBLK_ATTR_FUA | (buffered || !per_request_durability ? UBLK_ATTR_VOLATILE_CACHE : 0)
                        | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
        p.basic.logical_bs_shift = static_cast<__u8>(std::countr_zero(array_->block_size()));
        p.basic.physical_bs_shift = p.basic.logical_bs_shift;
        p.basic.io_min_shift = p.basic.logical_bs_shift;
        p.basic.io_opt_shift = 16;
        auto length = checked_mul(zones.front().length, factor);
        ensure(length <= UINT32_MAX, "native zone exceeds ublk chunk field");
        p.basic.max_sectors = 1_MiB / 512;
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
                auto pos =
                    static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tags[i]) << UBLK_TAG_OFF));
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
        std::size_t count = 0;
        std::size_t sectors = 0;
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
                auto pos =
                    static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tag) << UBLK_TAG_OFF));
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
                      << " largest=" << stats.largest << '\n';
        }
        std::cout << "native_read batches=" << read_batches_ << " coalesced_tags=" << read_tags_
                  << " parallel_random_tags=" << random_tags_ << '\n';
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

    void close() override
    {
        if (!read_only_)
        {
            array_->close();
        }
    }

    void maintain() override
    {
        if (read_only_)
        {
            return;
        }
        array_->tick(); // the 5 s commit when dirty (RFC 0023 4.4)
        if (auto job = array_->rebuild_status(); job && !job->paused && array_->step_rebuild())
        {
            std::cout << "native member rebuild completed" << '\n';
        }
        if (auto job = array_->maintenance_status(); job && !job->paused && array_->step_maintenance())
        {
            std::cout << "native maintenance completed" << '\n';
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
            auto position =
                static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tag) << UBLK_TAG_OFF));
            const bool write = op == UBLK_IO_OP_WRITE || op == UBLK_IO_OP_ZONE_APPEND;
            if (write_buffer_ && !write)
            {
                write_buffer_->flush();
            }
            frontend_request request;
            request.volume = volume_;
            request.sector = io.start_sector;
            request.sectors = io.nr_sectors;
            request.fua = (io.op_flags & UBLK_IO_F_FUA) != 0;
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
                require(std::cmp_equal(copied, data.size()), errc::io, "incomplete ublk write payload");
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
} // namespace tau::shora::lab
