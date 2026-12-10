#pragma once
// Conventional export of a translated block volume.
#include "pool_backend.hpp"

#include <utility>

namespace tau::shora::lab
{
class block_export_backend final : public export_backend
{
    std::unique_ptr<tau::shora::block_volume> block_;
    bool read_only_;
    bool deferred_ = false, failed_ = false;
    std::uint64_t gc_steps_ = 0, gc_copies_ = 0, gc_reclaimed_ = 0, deferred_requests_ = 0;
    std::shared_ptr<pool_session> pool_session_;
    std::optional<unsigned> read_depth_;
    std::shared_ptr<tau::shora::lab::native_write_buffer> realtime_buffer_;
    std::shared_ptr<tau::shora::stripe_array> array_; // the single-array export's array

public:
    block_export_backend(
        const std::string& volume,
        std::shared_ptr<tau::shora::stripe_array> array,
        bool read_only = false,
        std::optional<unsigned> read_depth = {}
    )
        : read_only_(read_only)
        , read_depth_(read_depth)
        , array_(array)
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

    unsigned queue_depth() const override
    {
        return read_depth_.value_or(32);
    }

private:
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
        std::size_t n = 0;
        std::size_t sectors = 0;
        std::vector<std::size_t> write_order;
        if (op == UBLK_IO_OP_WRITE)
        {
            write_order = lab::plan_block_writes(
                tags,
                desc,
                block_->io_limit_blocks(),
                block_->join_limit_blocks(),
                block_volume::max_scattered_blocks,
                static_cast<bool>(realtime_buffer_)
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
        { return static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tags[i]) << UBLK_TAG_OFF)); };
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
                    if (std::cmp_not_equal(copied, length))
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
                    result[i] = static_cast<int>(length); // At most one 1 MiB request.
                }
                if (!block_->try_join_write(start / 8, bytes, addresses))
                {
                    return {};
                }
                joined_writes_ += n;
                // A translated write completes before it is durable (RFC 0023 2.3): FUA commits it.
                if (std::ranges::any_of(
                        write_order,
                        [&](auto i) { return (desc[tags[i]].op_flags & UBLK_IO_F_FUA) != 0; }
                    ))
                {
                    block_->flush();
                }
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
        std::cout << "block_batch joined_writes=" << joined_writes_ << " parallel_reads=" << parallel_reads_ << '\n';
        std::cout << "block_gc steps=" << gc_steps_ << " copies=" << gc_copies_ << " reclaimed=" << gc_reclaimed_
                  << " deferrals=" << deferred_requests_ << '\n';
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
            std::cerr << "block GC stopped; reassembly required: " << error.what() << '\n';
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

    void close() override
    {
        if (read_only_)
        {
            return;
        }
        if (pool_session_)
        {
            pool_session_->close();
        }
        else
        {
            array_->close();
        }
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
            std::cout << "native member rebuild completed" << '\n';
        }
        if (auto job = block_->maintenance_status(); job && !job->paused && block_->step_maintenance())
        {
            std::cout << "native maintenance completed" << '\n';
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
        // Translated writes complete before they are durable (RFC 0023 2.3), except in the D8 build.
        p.basic.attrs = UBLK_ATTR_FUA
                        | (realtime_buffer_ || !tau::shora::per_request_durability ? UBLK_ATTR_VOLATILE_CACHE : 0)
                        | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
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
            auto position =
                static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tag) << UBLK_TAG_OFF));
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
                if (io.op_flags & UBLK_IO_F_FUA)
                {
                    block_->flush();
                }
            }
            else if (op == UBLK_IO_OP_WRITE)
            {
                byte_buffer bytes(static_cast<std::size_t>(io.nr_sectors) * 512);
                ssize_t n;
                do
                {
                    n = pread(cfd, bytes.data(), bytes.size(), position);
                } while (n < 0 && errno == EINTR);
                if (std::cmp_not_equal(n, bytes.size()))
                {
                    return -EIO;
                }
                if (!block_->try_write(lba, bytes))
                {
                    return defer();
                }
                if (io.op_flags & UBLK_IO_F_FUA)
                {
                    block_->flush();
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
} // namespace tau::shora::lab
