#include <tau/shora/meta/write_log.hpp>
#include "write_log_format.hpp"

#include <algorithm>
#include <atomic>
#include <thread>

namespace tau::shora::write_log
{
std::uint32_t frame_alignment(const devices& media, std::optional<std::uint32_t> requested)
{
    require(
        !requested || *requested == sector_bytes || *requested == block_bytes,
        errc::invalid,
        "expected a log block of 512 or 4096 bytes"
    );
    auto alignment = requested.value_or(sector_bytes);
    for (const auto& device : media)
    {
        if (!device)
        {
            continue;
        }
        if (!requested && device->physical_block_size() != sector_bytes)
        {
            alignment = block_bytes;
        }
        if (const auto* direct = dynamic_cast<const direct_access*>(device.get()))
        {
            const auto unit = direct->alignment();
            require(unit && block_bytes % unit == 0, errc::unsupported, "unsupported log transfer alignment");
            if (alignment % unit)
            {
                require(!requested, errc::invalid, "log block smaller than leg transfer alignment");
                alignment = block_bytes;
            }
        }
    }
    return alignment;
}

namespace
{
namespace codec = format_v3;

void validate(const binding& config, const devices& media, bool survivor = false)
{
    require(
        (config.legs == 1 || config.legs == 2) && config.segments >= 2 && config.segment_bytes >= 2 * block_bytes
            && config.segment_bytes <= max_segment_bytes && config.segment_bytes % block_bytes == 0,
        errc::invalid,
        "invalid log geometry"
    );
    frame_alignment(media, config.alignment);
    require(
        config.array != uuid{} && config.filesystem != uuid{} && config.log_set != uuid{} && config.epoch != uuid{}
            && config.geometry != digest{} && !config.volume.empty() && config.volume.size() <= 256,
        errc::invalid,
        "incomplete log binding"
    );
    auto size = checked_add(2 * block_bytes, checked_mul(config.segments, config.segment_bytes));
    for (std::size_t leg = 0; leg < config.legs; ++leg)
    {
        const auto& member = config.roster[leg];
        require(member.id != uuid{} && !member.identity.empty(), errc::invalid, "missing log device identity");
        if (survivor && !media[leg])
        {
            continue;
        }
        require(
            media[leg] && media[leg]->identity() == member.identity && media[leg]->size() >= size,
            errc::unavailable,
            "missing, misplaced or short log device"
        );
    }
    if (config.legs == 2)
    {
        require(
            config.roster[0].id != config.roster[1].id && config.roster[0].identity != config.roster[1].identity,
            errc::invalid,
            "duplicate log device"
        );
        if (!survivor)
        {
            const auto* domain = media[0]->flush_domain();
            require(!domain || domain != media[1]->flush_domain(), errc::invalid, "shared log flush domain");
        }
    }
    else
    {
        require(!media[1], errc::invalid, "unexpected second log device");
    }
}

std::array<std::shared_ptr<void>, 2> acquire(const binding& config, const devices& media)
{
    validate(config, media);
    std::array<std::shared_ptr<void>, 2> leases;
    for (std::size_t leg = 0; leg < config.legs; ++leg)
    {
        leases[leg] = media[leg]->try_acquire_writer();
        require(leases[leg] != nullptr, errc::unavailable, "log writer unavailable");
    }
    return leases;
}

void check_transition(const binding& config, const head& older, const head& newer)
{
    bool append = older.floor == newer.floor && older.committed.lsn < newer.committed.lsn
                  && older.committed.end < newer.committed.end
                  && newer.committed.end - older.committed.end <= max_group_bytes;
    bool release = older.committed == newer.committed && older.floor.lsn < newer.floor.lsn;
    require(
        newer.generation - older.generation == 1 && newer.previous == codec::common_digest(config, older)
            && (append || release),
        errc::corrupt,
        "unlinked log generations"
    );
}

inspection recover(
    const binding& config,
    const devices& media,
    std::optional<recovery_points> base,
    const visitor& visit,
    codec::frame_index* retained = nullptr
)
{
    inspection result;
    auto& selected = result.selected;
    std::optional<head> older;
    for (std::uint32_t leg = 0; leg < config.legs; ++leg)
    {
        if (!media[leg])
        {
            continue;
        }
        auto& copies = result.generations[leg];
        for (std::uint32_t copy = 0; copy < 2; ++copy)
        {
            auto block = codec::read_exact(*media[leg], copy * block_bytes, block_bytes);
            auto value = codec::decode_head(config, block, leg, copy);
            if (!value)
            {
                continue;
            }
            copies[copy] = value->generation;
            if (!selected.generation)
            {
                selected = *value;
            }
            else if (*value != selected && value != older)
            {
                require(!older, errc::corrupt, "conflicting log heads");
                older = *value;
                if (older->generation > selected.generation)
                {
                    std::swap(*older, selected);
                }
                check_transition(config, *older, selected);
            }
        }
        require(copies[0] || copies[1], errc::corrupt, "no valid head on log leg");
    }
    if (older)
    {
        // Legs may finish in either order, but a cut (including a cut
        // during repair) can interrupt only one phase. During A every B
        // is still old. During B every A is already new.
        bool all_a_new = true;
        bool all_b_old = true;
        for (std::size_t leg = 0; leg < config.legs; ++leg)
        {
            if (media[leg])
            {
                all_a_new &= result.generations[leg][0] == selected.generation;
                all_b_old &= result.generations[leg][1] == older->generation;
            }
        }
        require(all_a_new || all_b_old, errc::corrupt, "impossible torn log update");
    }
    auto points = base.value_or(recovery_points{selected.floor, selected.floor});
    require(
        selected.floor.lsn <= points.applied.lsn && points.applied.lsn <= points.required.lsn
            && points.required.lsn <= selected.committed.lsn,
        errc::corrupt,
        "log does not cover required interval"
    );
    // A writer owns the leases and builds a disposable view. Replay
    // while checking the last leg. A failure (even at the final anchor)
    // discards the view before any head repair. Offline visitors can
    // publish changes, so still validate every leg before invoking them.
    for (unsigned leg = 0; leg < config.legs; ++leg)
    {
        if (media[leg])
        {
            auto* index = leg + 1 == config.legs ? retained : nullptr;
            codec::scan(
                config,
                *media[leg],
                older ? *older : selected,
                selected,
                points,
                index ? visit : visitor{},
                index
            );
        }
    }
    if (visit && !retained)
    {
        codec::scan(config, *(media[0] ? media[0] : media[1]), selected, selected, points, visit);
    }
    return result;
}

void verify(const storage_device& device, std::uint64_t offset, const byte_buffer& expected)
{
    require(codec::read_exact(device, offset, expected.size()) == expected, errc::io, "log write verification failed");
}

} // namespace

// At most one phase is in flight. Reuse a worker for the second leg
// instead of creating a thread at each barrier. The submitter owns the
// callable and its buffers until both members have finished.
class mirror_io
{
    using task = std::function<void(storage_device&, std::uint32_t)>;
    const devices& media_;
    const task* job_ = nullptr;
    std::exception_ptr failure_;

    enum state
    {
        idle,
        queued,
        running
    };

    std::atomic<state> phase_ = idle;
    std::thread worker_;

    void wait_while(state current)
    {
#if defined(__x86_64__)
        // Back-to-back head writes often finish before a sleeping
        // thread can be scheduled. Bound polling on slow devices.
        for (unsigned i = 0; i < 128; ++i)
        {
            if (phase_.load() != current)
            {
                return;
            }
            __builtin_ia32_pause();
        }
#endif
        phase_.wait(current);
    }

    void submit(const task* job)
    {
        job_ = job;
        phase_.store(queued);
        phase_.notify_one();
    }

    void work()
    {
        for (;;)
        {
            wait_while(idle);
            auto expected = queued;
            if (!phase_.compare_exchange_strong(expected, running))
            {
                continue;
            }
            if (!job_)
            {
                return;
            }
            try
            {
                (*job_)(*media_[1], 1);
            }
            catch (...)
            {
                failure_ = std::current_exception();
            }
            phase_.store(idle);
            phase_.notify_one();
        }
    }

public:
    explicit mirror_io(const devices& media)
        : media_(media)
    {
        if (media[1] && media[0]->independent_member_io() && media[1]->independent_member_io())
        {
            worker_ = std::thread([this] { work(); });
        }
    }

    ~mirror_io()
    {
        if (worker_.joinable())
        {
            submit(nullptr);
            worker_.join();
        }
    }

    void run(const task& operation)
    {
        if (!worker_.joinable())
        {
            operation(*media_[0], 0);
            if (media_[1])
            {
                operation(*media_[1], 1);
            }
            return;
        }
        submit(&operation);
        try
        {
            operation(*media_[0], 0);
        }
        catch (...)
        {
            phase_.wait(queued);
            wait_while(running);
            throw;
        }
        // The first leg can finish before the helper is scheduled.
        // In that case take the unstarted task here. Only the thread
        // that claims queued may touch the second device.
        auto expected = queued;
        if (phase_.compare_exchange_strong(expected, idle))
        {
            operation(*media_[1], 1);
            return;
        }
        wait_while(running);
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
    }
};

namespace
{
void install(
    const binding& config,
    mirror_io& io,
    const head& value,
    bool read_back,
    const inspection* current = nullptr
)
{
    for (std::uint32_t copy = 0; copy < 2; ++copy)
    {
        io.run(
            [&](storage_device& device, std::uint32_t leg)
            {
                if (!current || current->generations[leg][copy] != value.generation)
                {
                    auto bytes = codec::encode_head(config, value, leg, copy);
                    // Format and repair the entire slot. In ordinary publication
                    // only the final sector changes, including the full-slot CRC.
                    const auto length = current || value.generation == 1 ? block_bytes : config.alignment;
                    device.write_fua((copy + 1) * block_bytes - length, std::span(bytes).last(length));
                    if (read_back)
                    {
                        verify(device, copy * block_bytes, bytes);
                    }
                }
            }
        );
    }
}
} // namespace

inspection inspect(
    const binding& config,
    const devices& media,
    std::optional<recovery_points> base,
    const visitor& visit
)
{
    validate(config, media);
    return recover(config, media, base, visit);
}

inspection inspect_survivor(
    const binding& config,
    std::uint32_t ordinal,
    std::shared_ptr<storage_device> survivor,
    std::optional<recovery_points> base,
    const visitor& visit
)
{
    require(config.legs == 2 && ordinal < 2 && survivor, errc::invalid, "expected one current mirror leg");
    devices media;
    media[ordinal] = std::move(survivor);
    validate(config, media, true);
    return recover(config, media, base, visit);
}

void format(const binding& config, const devices& media)
{
    auto leases = acquire(config, media);
    for (std::size_t leg = 0; leg < config.legs; ++leg)
    {
        auto slots = codec::read_exact(*media[leg], 0, 2 * block_bytes);
        require(std::ranges::all_of(slots, [](auto b) { return b == 0; }), errc::invalid, "log heads already in use");
    }
    auto zero = codec::genesis(config);
    mirror_io io(media);
    install(config, io, head{1, {}, zero, zero}, true);
}

writer::writer(
    binding config,
    devices media,
    std::optional<recovery_points> base,
    bool verify_writes,
    const visitor& replay
)
    : config_(std::move(config))
    , media_(std::move(media))
    , leases_(acquire(config_, media_))
    , io_(std::make_unique<mirror_io>(media_))
    , verify_writes_(verify_writes)
{
    auto current = recover(config_, media_, base, replay, &retained_);
    // A previous process may have seen a failed FUA. Make the verified
    // image durable before relying on it during repair or segment reuse.
    io_->run([](storage_device& device, std::uint32_t) { device.flush(); });
    install(config_, *io_, current.selected, true, &current);
    head_ = current.selected;
    visible_ = head_.committed;
}

writer::~writer() = default;

anchor writer::append(operation type, std::span<const item> items)
{
    require(!failed_, errc::io, "log writer fenced");
    visible_ = codec::encode(config_, head_, visible_, type, items, pending_, retained_);
    return visible_;
}

void writer::stage_body()
{
    require(!failed_, errc::io, "log writer fenced");
    // encode can still extend the last buffer. A single range retains
    // its FUA fast path. Issue at most one sealed range per new page.
    if (verify_writes_ || staged_ + 1 >= pending_.size())
    {
        return;
    }
    failed_ = true;
    const auto offset = codec::physical(config_, head_.committed.end + staged_bytes_);
    const auto& bytes = pending_[staged_];
    io_->run(
        [&](storage_device& device, std::uint32_t leg)
        {
            require(device.identity() == config_.roster[leg].identity, errc::unavailable, "log device changed");
            device.write_range(offset, bytes);
        }
    );
    staged_bytes_ += bytes.size();
    ++staged_;
    failed_ = false;
}

void writer::publish(head next)
{
    next.generation = checked_add(head_.generation, 1);
    next.previous = codec::common_digest(config_, head_);
    // Leave the latch set on every exception, including an ambiguous
    // completion. Only a new verified assembly may issue another write.
    failed_ = true;
    for (std::uint32_t leg = 0; leg < config_.legs; ++leg)
    {
        require(media_[leg]->identity() == config_.roster[leg].identity, errc::unavailable, "log device changed");
        if (verify_writes_)
        {
            for (std::uint32_t copy = 0; copy < 2; ++copy)
            {
                verify(*media_[leg], copy * block_bytes, codec::encode_head(config_, head_, leg, copy));
            }
        }
    }
    if (next.committed != head_.committed)
    {
        // FUA need not drain cached writes. Both bodies must survive
        // before either leg can advertise the new end.
        io_->run(
            [&](storage_device& device, std::uint32_t)
            {
                auto position = head_.committed.end;
                // A single range FUA covers the whole body, including a
                // coalesced group. Never use it to order other ranges.
                if (!verify_writes_ && pending_.size() == 1 && pending_.front().size() <= member_transfer)
                {
                    device.write_fua(codec::physical(config_, position), pending_.front());
                    return;
                }
                // The flush covers the staged prefix on this same leg.
                position += staged_bytes_;
                for (const auto& bytes : std::span(pending_).subspan(staged_))
                {
                    device.write_range(codec::physical(config_, position), bytes);
                    position += bytes.size();
                }
                device.flush();
                if (verify_writes_)
                {
                    position = head_.committed.end;
                    for (const auto& bytes : pending_)
                    {
                        verify(device, codec::physical(config_, position), bytes);
                        position += bytes.size();
                    }
                }
            }
        );
    }
    install(config_, *io_, next, verify_writes_);
    if (next.committed != head_.committed)
    {
        pending_.clear();
        staged_ = staged_bytes_ = 0;
    }
    head_ = next;
    failed_ = false;
}

anchor writer::commit()
{
    require(!failed_, errc::io, "log writer fenced");
    if (!pending_.empty())
    {
        auto next = head_;
        next.committed = visible_;
        publish(next);
    }
    return head_.committed;
}

void writer::release(const anchor& point)
{
    require(!failed_, errc::io, "log writer fenced");
    require(pending_.empty(), errc::invalid, "pending log group");
    release_committed(point);
}

void writer::release_committed(const anchor& point)
{
    require(!failed_, errc::io, "log writer fenced");
    require(point.lsn >= head_.floor.lsn && point.lsn <= head_.committed.lsn, errc::invalid, "invalid log release");
    if (point == head_.floor)
    {
        return;
    }
    auto count = point.lsn - head_.floor.lsn;
    require(
        count && count <= retained_.size() && retained_[count - 1].first == point,
        errc::invalid,
        "wrong log release anchor"
    );
    auto next = head_;
    next.floor = point;
    next.floor_header = retained_[count - 1].second;
    publish(next);
    for (std::size_t i = 0; i < count; ++i)
    {
        retained_.pop_front();
    }
}
} // namespace tau::shora::write_log
