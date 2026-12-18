#pragma once
// Zoned export of a multi-group pool volume.
#include "native_backend.hpp"

#include <ranges>
#include <utility>

namespace tau::shora::lab
{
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
            group.array->journal_layout(),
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

    // The clean shutdown of every group, data groups before the anchor (RFC 0023 6.4, 7.4).
    void close()
    {
        if (read_only)
        {
            return;
        }
        pool->close();
    }

    void maintain()
    {
        {
            // A poisoned group fails the whole pool (RFC 0023 2.7): every export's requests fail with EIO,
            // healthy groups' included, and the exports stop their devices. The groups change only on this
            // thread, under this lock.
            const std::scoped_lock lock(administration);
            if (std::ranges::any_of(sessions, [](const auto& s) { return s.array->poisoned(); }))
            {
                failed = true;
            }
        }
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
            // The staging timer and the 5 s commit of every group (RFC 0023 5.2, 4.4), data groups first.
            for (auto& s : std::views::reverse(sessions))
            {
                s.array->tick();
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
                    std::scoped_lock lock(administration);
                    if (pool->step_balance(1_MiB, owning_leases()))
                    {
                        std::cout << "pool balance completed" << '\n';
                    }
                }
            }
            else if (auto job = pool->move_status(); job && !job->paused && pool->step_move(1_MiB))
            {
                std::cout << "pool migration completed" << '\n';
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
        // Pool writes complete before they are durable (RFC 0023 2.2): FLUSH and FUA commit them.
        p.basic.attrs = cache_attributes | (read_only_ ? UBLK_ATTR_READ_ONLY : 0);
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

    void close() override
    {
        session_->close();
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

    // Set by a poisoned group or a failed maintenance step (main thread); the device fails (2.7).
    bool failed() const override
    {
        return session_->failed;
    }

    void resume_maintenance() override
    {
        session_->resume();
    }

    int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t& append) override
    {
        using namespace tau::shora;
        std::scoped_lock administration(session_->administration);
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
            auto position =
                static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tag) << UBLK_TAG_OFF));
            frontend_request request;
            request.volume = volume_;
            request.sectors = io.nr_sectors;
            request.fua = (io.op_flags & UBLK_IO_F_FUA) != 0;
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
            request.data.resize(static_cast<std::size_t>(io.nr_sectors) * 512);
            ssize_t copied;
            do
            {
                copied = pread(cfd, request.data.data(), request.data.size(), position);
            } while (copied < 0 && errno == EINTR);
            if (std::cmp_not_equal(copied, request.data.size()))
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
} // namespace tau::shora::lab
