#pragma once
// Native zoned array export over file or Linux members.
#include "export_backend.hpp"
#include "member_metrics.hpp"

#include <utility>

namespace tau::shora::lab
{
struct native_session
{
    std::shared_ptr<tau::shora::stripe_array> array;
    tau::shora::physical_geometry geometry;
};

// `batch_mib`: the array's zone_batch_bytes in MiB, 0 for its default (RFC 0023 5.2, 7.3).
inline native_session open_native(
    const std::vector<std::string>& paths,
    bool read_only = false,
    unsigned batch_mib = 0,
    bool no_stripe_cache = false,
    std::uint32_t checkpoint_run_target = 0,
    std::shared_ptr<member_metrics> metrics = {},
    std::optional<std::size_t> index_pages = {}
)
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
    array_options options;
    if (index_pages)
    {
        // Set the checksum cache budget before the recovery walk populates it.
        options.index_cache_pages = *index_pages;
        std::cout << "native_index cache_pages=" << options.index_cache_pages << '\n';
    }
    if (metrics)
    {
        for (const auto& device : members.data)
        {
            metrics->add(device.get());
        }
        options.io = std::make_shared<io::engine>(io::backend::automatic, 0, 32, metrics);
    }
    options.checkpoint_run_target = checkpoint_run_target;
    options.zone_batch_bytes = static_cast<std::uint64_t>(batch_mib) << 20;
    if (store.config().layout == raid_layout::raid10)
    {
        // Keep the next mirror span in cache while the first is consumed.
        options.stripe_cache_bytes = 1024_MiB;
        options.read_inflight_bytes = 256_MiB;
        options.readahead_window = 8_MiB;
    }
    if (no_stripe_cache)
    {
        options.stripe_cache_bytes = 0;
    }
    auto array = std::make_shared<stripe_array>(std::move(store), members.data, options);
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
    // Holds the volume's lease (7.5). The queue thread submits through it, so its completions are delivered
    // on that thread.
    std::unique_ptr<tau::shora::volume_view> view_;
    std::string volume_;
    ublk_params parameters_{};
    std::uint64_t read_batches_ = 0, read_tags_ = 0, random_tags_ = 0;
    std::optional<tau::shora::lab::read_workers> read_workers_;
    bool read_only_;
    std::unique_ptr<native_tags> tags_; // after the view and the array: destroyed first

public:
    static int error_code(tau::shora::errc code)
    {
        return ublk_error(code);
    }

    static int copy_to_request(int fd, const void* data, std::size_t length, off_t position)
    {
        return tau::shora::lab::copy_to_request(fd, data, length, position);
    }

    native_backend(
        std::string volume,
        const native_session& session,
        std::uint32_t reserved_zones = 0,
        bool read_only = false,
        bool finite_zone_limits = false
    )
        : array_(session.array)
        , view_(array_->open_view(volume))
        , volume_(std::move(volume))
        , read_only_(read_only)
    {
        using namespace tau::shora;
        auto zones = array_->report_volume(volume_);
        auto factor = array_->block_size() / 512;
        auto& p = parameters_;
        p.len = sizeof(p);
        p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_ZONED;
        // A native write completes before it is durable, staged in the array's RAM or in the members' caches
        // (RFC 0023 2.7).
        p.basic.attrs = cache_attributes | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
        p.basic.logical_bs_shift = static_cast<__u8>(std::countr_zero(array_->block_size()));
        p.basic.physical_bs_shift = p.basic.logical_bs_shift;
        p.basic.io_min_shift = p.basic.logical_bs_shift;
        p.basic.io_opt_shift = 16;
        auto length = checked_mul(zones.front().length, factor);
        ensure(length <= UINT32_MAX, "native zone exceeds ublk chunk field");
        p.basic.max_sectors = 1_MiB / 512;
        p.basic.chunk_sectors = static_cast<__u32>(length);
        p.basic.dev_sectors = checked_mul(zones.size(), length);
        p.zoned = native_zone_parameters(
            *array_,
            session.geometry,
            zones,
            reserved_zones,
            p.basic.max_sectors,
            finite_zone_limits
        );
        tags_ = std::make_unique<native_tags>(
            *array_,
            *view_,
            volume_,
            native_tags::geometry{array_->block_size(), length, p.basic.max_sectors},
            queue_depth()
        );
    }

    native_backend(const native_backend&) = delete;
    native_backend& operator=(const native_backend&) = delete;
    native_backend(native_backend&&) = delete;
    native_backend& operator=(native_backend&&) = delete;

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
                result[i] = copy_to_request(fd, bytes.data(), bytes.size(), ublk_position(tags[i]));
            }
        }
        return result;
    }

    std::vector<int> batch(int fd, std::span<const unsigned> tags, const ublksrv_io_desc* desc) override
    {
        using namespace tau::shora;
        const auto& first = desc[tags.front()];
        const auto factor = array_->block_size() / 512;
        // A poisoned array fails each tag on its own (2.7).
        if ((first.op_flags & 0xff) != UBLK_IO_OP_READ || first.start_sector % factor || array_->poisoned())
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
                std::vector<lab::read_workers::read_function> reads;
                stripe_read_batch plan;
                for (auto tag : tags)
                {
                    const auto& io = desc[tag];
                    if (reads.size() == 8 || io.op_flags != first.op_flags || io.nr_sectors != 8
                        || io.start_sector % factor)
                    {
                        break;
                    }
                    auto read = array_->prepare_stripe_read(volume_, io.start_sector / factor, 8 / factor, &plan);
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
            auto bytes = array_->read_volume(volume_, first.start_sector / factor, sectors / factor);
            std::size_t offset = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto tag = tags[i];
                const auto length = desc[tag].nr_sectors * 512U;
                results[i] = copy_to_request(fd, bytes.data() + offset, length, ublk_position(tag));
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
        const auto stats = array_->concurrency_stats();
        const auto queues = array_->queues_created();
        std::cout << "native_metrics checkpoints=" << stats.full_checkpoints
                  << " journal_transactions=" << stats.journal_transactions
                  << " journal_groups=" << stats.journal_groups << " inline_queues=" << queues.inline_queues
                  << " thread_queues=" << queues.threads << " uring_queues=" << queues.uring
                  << " simulated_queues=" << queues.simulated << " flush_waits=" << stats.flush_waits.count
                  << " flush_wait_ns=" << stats.flush_waits.total_ns << " flush_max_ns=" << stats.flush_waits.max_ns
                  << " fua_waits=" << stats.fua_waits.count << " fua_wait_ns=" << stats.fua_waits.total_ns
                  << " fua_max_ns=" << stats.fua_waits.max_ns << '\n';
        std::cout << "native_staging requests=" << stats.staged << " batches=" << stats.batches
                  << " forced=" << stats.forced << " timed=" << stats.timed << " budget_waits=" << stats.budget_waits
                  << " peak_member_writes=" << stats.peak_member_writes << '\n';
        const auto reads = array_->read_stats();
        std::cout << "native_read batches=" << read_batches_ << " coalesced_tags=" << read_tags_
                  << " parallel_random_tags=" << random_tags_ << " member_reads=" << reads.member_reads
                  << " cache_hits=" << reads.cache_hits << " prefetched=" << reads.prefetched
                  << " prefetch_dropped=" << reads.prefetch_dropped << " degraded=" << reads.degraded << '\n';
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
        array_->tick(); // the staging timer and the 5 s commit when dirty (RFC 0023 5.2, 4.4)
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

    // Every tag is served by start(); process() is not used.
    int process(int, unsigned, const ublksrv_io_desc&, std::uint64_t&) override
    {
        return -EOPNOTSUPP;
    }

    bool asynchronous() const override
    {
        return true;
    }

    void start(int cfd, unsigned tag, const ublksrv_io_desc& io) override
    {
        tags_->start(cfd, tag, io);
    }

    bool poll() override
    {
        return tags_->poll(false);
    }

    std::vector<tag_result> take(int cfd) override
    {
        return tags_->take(cfd);
    }

    void quiesce() noexcept override
    {
        tags_->quiesce();
    }

    bool failed() const override
    {
        return tags_->failed();
    }
};
} // namespace tau::shora::lab
