#pragma once
// Conventional export of a translated block volume.
#include "direct_cache.hpp"
#include "pool_backend.hpp"
#include "random_writeback.hpp"

#include <utility>

namespace tau::shora::lab
{
class block_export_backend final : public export_backend
{
    std::unique_ptr<tau::shora::block_volume> block_;
    std::optional<random_writeback> writeback_;
    bool measure_ = false;
    std::shared_ptr<record_cache> measured_cache_;
    std::shared_ptr<direct_cache_file> measured_file_;
    std::chrono::steady_clock::time_point next_sample_{};
    bool read_only_;
    bool deferred_ = false, failed_ = false;
    std::uint64_t gc_steps_ = 0, gc_copies_ = 0, gc_reclaimed_ = 0, deferred_requests_ = 0;
    std::shared_ptr<pool_session> pool_session_;
    std::optional<unsigned> read_depth_;
    std::shared_ptr<tau::shora::stripe_array> array_; // the single-array export's array

public:
    // The standalone queue is the only writer. Parallel reads have joined
    // before poll() runs, so each line is one consistent queue snapshot.
    void measure(std::shared_ptr<record_cache> cache, std::shared_ptr<direct_cache_file> file)
    {
        measure_ = true;
        measured_cache_ = std::move(cache);
        measured_file_ = std::move(file);
    }

private:
    random_writeback::counters totals() const
    {
        auto result = writeback_ ? writeback_->stats() : random_writeback::counters{};
        result.gc_steps += gc_steps_;
        result.gc_copies += gc_copies_;
        result.gc_reclaimed += gc_reclaimed_;
        return result;
    }

    void sample()
    {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_sample_)
        {
            return;
        }
        next_sample_ = now + std::chrono::seconds(1);
        const auto c = measured_cache_ ? measured_cache_->stats() : record_cache::statistics{};
        const auto a = array_->concurrency_stats();
        const auto w = totals();
        std::cout << "block_sample hits=" << c.hits << " misses=" << c.misses << " writes=" << c.writes
                  << " errors=" << c.errors << " corrupt=" << c.corrupt << " slots=" << c.slots
                  << " touched=" << (measured_file_ ? measured_file_->touched() : 0) << " staged=" << w.staged
                  << " drains=" << w.drains << " timed=" << w.timed << " full=" << w.full << " fallback=" << w.fallback
                  << " joined=" << joined_writes_ << " steps=" << w.gc_steps << " copies=" << w.gc_copies
                  << " reclaimed=" << w.gc_reclaimed << " deferrals=" << deferred_requests_
                  << " checkpoints=" << a.full_checkpoints << " checkpoint_ns=" << a.checkpoint_ns
                  << " last_ns=" << a.last_checkpoint_ns << " max_ns=" << a.max_checkpoint_ns
                  << " last_runs=" << a.last_checkpoint_runs << " max_runs=" << a.max_checkpoint_runs
                  << " publish_unix_ns=" << a.last_publish_unix_ns << " capture_ns=" << a.last_capture_ns
                  << " barrier_ns=" << a.last_barrier_ns << " encode_ns=" << a.last_commit.encode_ns
                  << " invalidate_ns=" << a.last_commit.invalidate_ns << " prepare_ns=" << a.last_commit.prepare_ns
                  << " write_ns=" << a.last_commit.write_ns << " flush_ns=" << a.last_commit.flush_ns
                  << " verify_ns=" << a.last_commit.verify_ns << " certificate_ns=" << a.last_commit.certificate_ns
                  << " write_submit_ns=" << a.last_commit.write_submit_ns
                  << " write_wait_ns=" << a.last_commit.write_wait_ns
                  << " flush_submit_ns=" << a.last_commit.flush_submit_ns
                  << " flush_wait_ns=" << a.last_commit.flush_wait_ns
                  << " verify_submit_ns=" << a.last_commit.verify_submit_ns
                  << " verify_wait_ns=" << a.last_commit.verify_wait_ns
                  << " max_window_ns=" << a.last_commit.max_window_ns << " page_bytes=" << a.last_commit.page_bytes
                  << " span_bytes=" << a.last_commit.span_bytes << '\n';
    }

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
        // Preserve the queue order across a staged prefix. The single-tag
        // path drains before reads, discards, large writes or barriers.
        if (tags.size() < 2 || buffered() || (writeback_ && writeback_->failed()))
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
                block_volume::max_scattered_blocks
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
        const auto w = totals();
        std::cout << "block_batch joined_writes=" << joined_writes_ << " parallel_reads=" << parallel_reads_ << '\n';
        std::cout << "block_gc steps=" << w.gc_steps << " copies=" << w.gc_copies << " reclaimed=" << w.gc_reclaimed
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

    bool buffered() const override
    {
        return writeback_ && writeback_->pending();
    }

    bool poll() override
    {
        if (writeback_ && writeback_->pending() && !writeback_->failed())
        {
            writeback_->poll();
        }
        if (measure_)
        {
            sample();
        }
        std::unique_lock<std::mutex> administration;
        if (pool_session_)
        {
            administration = std::unique_lock(pool_session_->administration);
        }
        if (failed_ || read_only_ || (pool_session_ && (!deferred_ || pool_session_->failed || !block_->writable())))
        {
            return false;
        }
        // A first copy opens the reserve. The next foreground append can
        // then succeed even with thousands of live pages left. Keep paying
        // down that same victim between batches, including when a buffered
        // drain started GC without returning deferred to the queue.
        if (!deferred_ && !block_->gc_status())
        {
            return false;
        }
        deferred_ = false;
        try
        {
            auto step = pool_session_ ? block_->step_gc(256, 1) : block_->step_gc(4096, 8);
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

    void set_cache(std::shared_ptr<tau::shora::record_cache> cache, bool writeback)
    {
        // Called once, before the queue starts. Allocate before attaching so
        // allocation failure can fall back to a fully uncached export.
        if (writeback)
        {
            ensure(!pool_session_ && !read_only_, "write-back requires a writable standalone volume");
            random_writeback buffer(*block_);
            block_->set_cache(std::move(cache), tau::shora::block_volume::cache_admission::random);
            writeback_.emplace(std::move(buffer));
            return;
        }
        block_->set_cache(std::move(cache), tau::shora::block_volume::cache_admission::random);
    }

    void finish() override
    {
        if (writeback_)
        {
            writeback_->drain();
        }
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

    // The device fails once the array is poisoned (RFC 0023 2.7), or, for a pool export, once the pool
    // session failed: pool_session::maintain checks its groups on the main thread.
    bool failed() const override
    {
        return (writeback_ && writeback_->failed())
               || (array_ ? array_->poisoned() : pool_session_ && pool_session_->failed);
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
        if (array_)
        {
            array_->tick(); // the staging timer and the 5 s commit when dirty (RFC 0023 5.2, 4.4)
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
        // Translated writes complete before they are durable (RFC 0023 2.3).
        p.basic.attrs = cache_attributes | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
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
            const bool stage =
                writeback_ && op == UBLK_IO_OP_WRITE && !(io.op_flags & UBLK_IO_F_FUA) && io.nr_sectors == 8;
            if (writeback_ && !stage)
            {
                writeback_->drain();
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
                if (stage)
                {
                    writeback_->stage(lba, bytes);
                    return static_cast<int>(bytes.size());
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
