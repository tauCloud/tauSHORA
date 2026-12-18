#pragma once
// Asynchronous per-tag service of one ublk queue on the native array API (RFC 0023 7.5, S1-16). No
// liburing: the queue loop in ublk_export.hpp fetches and commits the tags, and the unit tests drive this
// state machine with a fake queue.
#include <tau/shora/array/stripe_array.hpp>
#include "pool_zone_budget.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <linux/blkzoned.h>
#include <linux/ublk_cmd.h>
#include <unistd.h>

namespace tau::shora::lab
{
inline ublk_param_zoned native_zone_parameters(
    const stripe_array& array,
    const physical_geometry& geometry,
    std::span<const stripe_zone_report> zones,
    std::uint32_t reserved,
    std::uint32_t append_sectors,
    bool finite_zone_limits = false
)
{
    require(!zones.empty() && zones.size() <= UINT32_MAX, errc::bounds, "invalid native ublk zone count");
    zone_usage other{reserved, reserved};
    if (!reserved)
    {
        // Compute once before serving requests. A closed partial zone on a different volume
        // still consumes an active slot even when this is the only live export.
        const auto all = array.report_zones();
        const auto outside = [&](auto uses)
        {
            const auto n = std::ranges::count_if(all, uses) - std::ranges::count_if(zones, uses);
            require(n >= 0, errc::resource, "zone usage changed during export");
            return static_cast<std::uint32_t>(n);
        };
        other.open = outside([](const auto& z)
                             { return z.state == zone_state::implicit_open || z.state == zone_state::explicit_open; });
        other.active =
            outside([](const auto& z) { return z.state != zone_state::empty && z.state != zone_state::full; });
    }
    const auto limits = export_zone_budget(geometry, array.journal_layout(), array.rebuild_status().has_value(), other);
    // SET_PARAMS rejects a limit larger than the exported device, even if the array is larger.
    auto count = static_cast<std::uint32_t>(zones.size());
    // Linux reports a limit equal to the zone count as zero (unlimited). Small
    // zoned Btrfs volumes can stall on first fsync in that mode on Backports.
    if (finite_zone_limits)
    {
        require(count > 1, errc::bounds, "finite zone limits require at least two zones");
        --count;
        require(
            std::ranges::any_of(
                zones,
                [](const auto& z) { return z.state == zone_state::empty || z.state == zone_state::full; }
            ),
            errc::resource,
            "all zones already active, cannot advertise a finite active limit"
        );
    }
    ublk_param_zoned zoned{};
    zoned.max_open_zones = std::min(limits.max_open, count);
    zoned.max_active_zones = std::min(limits.max_active, count);
    zoned.max_zone_append_sectors = append_sectors;
    return zoned;
}

inline int ublk_error(errc code)
{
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

// The user-copy window of a tag of queue 0.
inline off_t ublk_position(unsigned tag)
{
    return static_cast<off_t>(UBLKSRV_IO_BUF_OFFSET + (static_cast<std::uint64_t>(tag) << UBLK_TAG_OFF));
}

inline int copy_to_request(int fd, const void* data, std::size_t length, off_t position)
{
    ssize_t result;
    do
    {
        result = pwrite(fd, data, length, position);
    } while (result < 0 && errno == EINTR);
    return std::cmp_equal(result, length) ? static_cast<int>(result) : -EIO;
}

inline bool copy_from_request(int fd, std::span<std::uint8_t> data, off_t position)
{
    ssize_t result;
    do
    {
        result = pread(fd, data.data(), data.size(), position);
    } while (result < 0 && errno == EINTR);
    return std::cmp_equal(result, data.size());
}

// One ublk queue's tags. A fetched tag owns one volume_request and its buffer from begin() until its
// `done` runs. `done` only records the completion: it never blocks, takes no lock and touches only its slot
// and the completion list, whose capacity holds every tag. The queue thread commits a tag to Linux after
// take(), so a tag is committed once per fetch. Every call runs on the queue thread, which submits the
// requests and is therefore the thread their completions are delivered to (7.5). Consecutive fetches of a
// tag use alternate request objects, so a late `done` for the previous fetch is told apart from the
// current one's and ignored. Nothing here may be destroyed while a request runs: see ~native_tags.
class tag_slots
{
public:
    enum class phase : std::uint8_t
    {
        kernel,    // Linux owns the tag (a fetch is outstanding), or the queue serves it without a slot
        running,   // its request was started and its `done` has not run
        completed, // `done` ran; the tag waits for take()
    };

    struct slot
    {
        std::array<volume_request, 2> requests; // the current fetch's is requests[generation % 2]
        std::vector<std::uint8_t> buffer;       // the request's bytes, kept until `done` and reused by the next fetch
        tag_slots* owner = nullptr;
        std::uint64_t generation = 0; // fetches started
        unsigned tag = 0;
        phase state = phase::kernel;
        std::uint8_t op = 0; // the ublk operation
        int value = 0;       // what a success reports to Linux when take() does not compute it

        volume_request& request() noexcept
        {
            return requests[generation % 2];
        }
    };

    explicit tag_slots(unsigned depth)
        : slots_(std::make_unique<slot[]>(depth))
        , depth_(depth)
    {
        completed_.reserve(depth);
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            slots_[tag].owner = this;
            slots_[tag].tag = tag;
        }
    }

    tag_slots(const tag_slots&) = delete;
    tag_slots& operator=(const tag_slots&) = delete;
    tag_slots(tag_slots&&) = delete;
    tag_slots& operator=(tag_slots&&) = delete;
    ~tag_slots() = default;

    unsigned depth() const noexcept
    {
        return depth_;
    }

    // A fetched tag's slot, its request reset and its buffer sized to `bytes`.
    slot& begin(unsigned tag, std::uint8_t op, std::size_t bytes)
    {
        require(tag < depth_ && slots_[tag].state == phase::kernel, errc::invalid, "ublk tag started twice");
        auto& s = slots_[tag];
        s.buffer.resize(bytes);
        ++s.generation;
        auto& r = s.request();
        r = {};
        r.done = &tag_slots::done;
        r.context = &s;
        s.op = op;
        s.value = 0;
        s.state = phase::running;
        ++running_;
        return s;
    }

    // Completes a started request that was never submitted, as its `done` would.
    static void finish(slot& s, status result, int value = 0) noexcept
    {
        s.value = value;
        auto& r = s.request();
        r.result = result;
        r.completed = true;
        done(r);
    }

    // The tags whose requests completed, in completion order; Linux owns them again.
    std::vector<unsigned> take()
    {
        std::vector<unsigned> out;
        out.swap(completed_);
        completed_.reserve(depth_);
        for (const auto tag : out)
        {
            slots_[tag].state = phase::kernel;
        }
        return out;
    }

    slot& at(unsigned tag)
    {
        require(tag < depth_, errc::bounds, "ublk tag out of range");
        return slots_[tag];
    }

    unsigned running() const noexcept
    {
        return running_;
    }

    // Completions of a slot that was not running, or of an earlier fetch: ignored, so no tag is committed
    // twice, and counted.
    std::uint64_t duplicates() const noexcept
    {
        return duplicates_;
    }

private:
    static void done(volume_request& r) noexcept
    {
        auto& s = *static_cast<slot*>(r.context);
        auto& owner = *s.owner;
        if (s.state != phase::running || &r != &s.request() || owner.completed_.size() == owner.completed_.capacity())
        {
            ++owner.duplicates_;
            return;
        }
        s.state = phase::completed;
        --owner.running_;
        owner.completed_.push_back(s.tag); // within the reserved capacity: never allocates
    }

    std::unique_ptr<slot[]> slots_;
    unsigned depth_;
    unsigned running_ = 0;
    std::uint64_t duplicates_ = 0;
    std::vector<unsigned> completed_;
};

// A ublk command's outcome.
struct tag_result
{
    unsigned tag = 0;
    int result = 0;
    std::uint64_t append = 0;
};

// Serves the tags of one native zoned volume through one volume_view (7.5): each fetched tag becomes one
// asynchronous volume_request, and many stay in flight. Reads, FLUSH and zone commands complete within
// submit(); writes complete into staging or once their member writes (and, for FUA, the commit) have.
class native_tags
{
public:
    struct geometry
    {
        std::uint32_t block_size = 512;
        std::uint64_t zone_sectors = 0; // 512-byte sectors
        std::uint32_t max_sectors = 0;
    };

    native_tags(stripe_array& array, volume_view& view, std::string volume, geometry shape, unsigned depth)
        : array_(array)
        , view_(view)
        , volume_(std::move(volume))
        , shape_(shape)
        , factor_(shape.block_size / 512)
        , slots_(std::make_unique<tag_slots>(depth))
    {
    }

    native_tags(const native_tags&) = delete;
    native_tags& operator=(const native_tags&) = delete;
    native_tags(native_tags&&) = delete;
    native_tags& operator=(native_tags&&) = delete;

    ~native_tags()
    {
        if (slots_->running() != 0)
        {
            // A request the array never completed (quiesce() failed): its `done` could still run and touch
            // its slot, its buffer and the slots' owner, so all of them stay allocated for the process's life.
            [[maybe_unused]] auto* kept = slots_.release();
        }
    }

    // Starts a fetched tag. Anything invalid, REPORT_ZONES and every request of a poisoned array (EIO,
    // 2.7) complete at once.
    void start(int cfd, unsigned tag, const ublksrv_io_desc& io)
    {
        const auto op = static_cast<std::uint8_t>(io.op_flags & 0xff);
        const auto bytes = static_cast<std::size_t>(io.nr_sectors) * 512;
        const bool data = op == UBLK_IO_OP_READ || op == UBLK_IO_OP_WRITE || op == UBLK_IO_OP_ZONE_APPEND
                          || op == UBLK_IO_OP_WRITE_ZEROES;
        auto& s = slots_->begin(tag, op, data && io.nr_sectors <= shape_.max_sectors ? bytes : 0);
        auto& r = s.request();
        if (array_.poisoned())
        {
            tag_slots::finish(s, fail(errc::io, "native array poisoned: reassembly required"));
            return;
        }
        const bool zone_op = op == UBLK_IO_OP_ZONE_OPEN || op == UBLK_IO_OP_ZONE_CLOSE || op == UBLK_IO_OP_ZONE_FINISH
                             || op == UBLK_IO_OP_ZONE_RESET;
        if ((data && (!io.nr_sectors || io.nr_sectors > shape_.max_sectors || io.nr_sectors % factor_))
            || ((data || zone_op) && io.start_sector % factor_)
            || ((zone_op || op == UBLK_IO_OP_ZONE_APPEND) && io.start_sector % shape_.zone_sectors)
            || (zone_op && io.nr_sectors && io.nr_sectors != shape_.zone_sectors))
        {
            tag_slots::finish(s, fail(errc::invalid, "invalid native ublk request"));
            return;
        }
        r.lba = io.start_sector / factor_;
        r.blocks = io.nr_sectors / factor_;
        r.fua = (io.op_flags & UBLK_IO_F_FUA) != 0;
        try
        {
            switch (op)
            {
                case UBLK_IO_OP_READ:
                    r.op = volume_op::read;
                    r.data = s.buffer;
                    break;
                case UBLK_IO_OP_WRITE:
                case UBLK_IO_OP_ZONE_APPEND:
                    if (!copy_from_request(cfd, s.buffer, ublk_position(tag)))
                    {
                        tag_slots::finish(s, fail(errc::io, "incomplete ublk write payload"));
                        return;
                    }
                    r.op = op == UBLK_IO_OP_WRITE ? volume_op::write : volume_op::append;
                    r.data = s.buffer;
                    break;
                case UBLK_IO_OP_WRITE_ZEROES:
                    // The array has no zero-write operation: an ordinary write of zeroes.
                    std::fill(s.buffer.begin(), s.buffer.end(), std::uint8_t{0});
                    r.op = volume_op::write;
                    r.data = s.buffer;
                    break;
                case UBLK_IO_OP_FLUSH:
                    r.op = volume_op::flush;
                    break;
                case UBLK_IO_OP_ZONE_OPEN:
                    r.op = volume_op::open;
                    break;
                case UBLK_IO_OP_ZONE_CLOSE:
                    r.op = volume_op::close;
                    break;
                case UBLK_IO_OP_ZONE_FINISH:
                    r.op = volume_op::finish;
                    break;
                case UBLK_IO_OP_ZONE_RESET:
                    r.op = volume_op::reset;
                    break;
                case UBLK_IO_OP_ZONE_RESET_ALL:
                    tag_slots::finish(s, reset_all());
                    return;
                case UBLK_IO_OP_REPORT_ZONES:
                {
                    const auto copied = report(cfd, tag, io);
                    tag_slots::finish(s, {}, copied);
                    return;
                }
                default:
                    tag_slots::finish(s, fail(errc::unsupported, "unsupported native ublk operation"));
                    return;
            }
            view_.submit(r);
        }
        // volume_view::submit completes the array's own failures; anything else (a report, an allocation)
        // fails the tag here, once: a request already completed is left alone.
        catch (const error& e)
        {
            std::cerr << "native request: " << e.what() << '\n';
            if (s.state == tag_slots::phase::running && !r.completed)
            {
                tag_slots::finish(s, fail(e.code, "native ublk request failed"));
            }
        }
        catch (const std::exception& e)
        {
            std::cerr << "native request: " << e.what() << '\n';
            if (s.state == tag_slots::phase::running && !r.completed)
            {
                tag_slots::finish(s, fail(errc::io, "native ublk request failed"));
            }
        }
    }

    // Delivers the thread's finished requests; with `wait`, waits for progress first. True while the
    // thread has anything in flight on the array (its requests, or batches it closed).
    bool poll(bool wait)
    {
        try
        {
            return view_.poll(wait) || slots_->running() != 0;
        }
        catch (const std::exception& e)
        {
            std::cerr << "native completion failed: " << e.what() << '\n';
            broken_ = true;
            return slots_->running() != 0;
        }
    }

    // The completed tags with their ublk results; read data is copied to Linux here, not in `done`.
    std::vector<tag_result> take(int cfd)
    {
        std::vector<tag_result> out;
        for (const auto tag : slots_->take())
        {
            auto& s = slots_->at(tag);
            tag_result c{tag, 0, 0};
            const auto& r = s.request();
            if (!r.result)
            {
                c.result = ublk_error(r.result.code());
                std::cerr << "native request: " << r.result.message() << '\n';
            }
            else
            {
                switch (s.op)
                {
                    case UBLK_IO_OP_READ:
                        c.result = copy_to_request(cfd, s.buffer.data(), s.buffer.size(), ublk_position(tag));
                        break;
                    case UBLK_IO_OP_ZONE_APPEND:
                        c.append = r.result_lba * factor_;
                        c.result = static_cast<int>(s.buffer.size());
                        break;
                    case UBLK_IO_OP_WRITE:
                    case UBLK_IO_OP_WRITE_ZEROES:
                        c.result = static_cast<int>(s.buffer.size());
                        break;
                    default:
                        c.result = s.value;
                        break;
                }
            }
            out.push_back(c);
        }
        return out;
    }

    // Waits for every request in flight, discarding the completions: the queue is going away.
    void quiesce() noexcept
    {
        try
        {
            while (view_.poll(true))
            {
            }
            (void)slots_->take();
        }
        catch (...)
        {
            broken_ = true; // nothing is left to commit
        }
    }

    unsigned running() const noexcept
    {
        return slots_->running();
    }

    // The device must fail (2.7): the array is poisoned, or a completion went wrong.
    bool failed() const noexcept
    {
        return array_.poisoned() || broken_ || slots_->duplicates() != 0;
    }

    tag_slots& slots() noexcept
    {
        return *slots_;
    }

private:
    status reset_all()
    {
        const auto zones = array_.report_volume(volume_).size();
        for (std::size_t i = 0; i < zones; ++i)
        {
            // Zone commands complete within submit() (7.5).
            volume_request reset;
            reset.op = volume_op::reset;
            reset.lba = i * (shape_.zone_sectors / factor_);
            view_.submit(reset);
            if (!reset.completed)
            {
                return fail(errc::io, "a native zone reset did not complete");
            }
            TAU_SHORA_TRY(reset.result);
        }
        return {};
    }

    int report(int cfd, unsigned tag, const ublksrv_io_desc& io)
    {
        const auto zones = array_.report_volume(volume_);
        const auto first = io.start_sector / shape_.zone_sectors;
        std::vector<blk_zone> out;
        for (auto i = first; i < zones.size() && out.size() < io.nr_zones; ++i)
        {
            const auto& r = zones[i];
            blk_zone z{};
            z.start = checked_mul(r.start, factor_);
            z.len = checked_mul(r.length, factor_);
            z.capacity = checked_mul(r.capacity, factor_);
            z.wp = checked_mul(r.wp, factor_);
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
            out.push_back(z);
        }
        return copy_to_request(cfd, out.data(), out.size() * sizeof(blk_zone), ublk_position(tag));
    }

    stripe_array& array_;
    volume_view& view_;
    std::string volume_;
    geometry shape_;
    std::uint32_t factor_;
    std::unique_ptr<tag_slots> slots_;
    bool broken_ = false;
};
} // namespace tau::shora::lab
