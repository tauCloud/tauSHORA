#include <tau/shora/meta/write_log.hpp>
#include "write_log_format.hpp"

#include <algorithm>
#include <atomic>
#include <map>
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
namespace codec = format_v5;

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
    bool append = older.floor == newer.floor && older.floor_header == newer.floor_header
                  && older.committed.lsn < newer.committed.lsn && older.committed.end < newer.committed.end
                  && newer.committed.end - older.committed.end <= max_group_bytes;
    bool release = older.committed == newer.committed && older.floor.lsn < newer.floor.lsn;
    require(
        newer.generation - older.generation == 1 && newer.previous == codec::common_digest(config, older)
            && (append || release),
        errc::corrupt,
        "unlinked log generations"
    );
}

// During a compact update the destination can still contain g-1,
// the other bank holds g and either new record can already name g+1.
// A release overwrites both banks before any reuse, so even the
// oldest of these heads still describes protected bytes.
head elect_pairs(const binding& config, const devices& media, inspection& result, std::optional<anchor>& intermediate)
{
    std::map<std::uint64_t, head> history;
    std::array<std::uint64_t, 2> latest{};
    for (unsigned leg = 0; leg < config.legs; ++leg)
    {
        if (!media[leg])
        {
            continue;
        }
        for (unsigned bank : {0, 1})
        {
            auto block = codec::read_exact(*media[leg], bank * block_bytes, block_bytes);
            std::array<std::uint64_t, 2> pair{};
            for (unsigned copy : {0, 1})
            {
                if (auto h = codec::decode_head(config, block, leg, bank, copy))
                {
                    const auto g = h->generation;
                    auto [it, added] = history.emplace(g, *h);
                    require(added || it->second == *h, errc::corrupt, "conflicting log heads");
                    latest[leg] = std::max(latest[leg], g);
                    pair[copy] = g;
                }
            }
            if (pair[0] == pair[1])
            {
                result.generations[leg][bank] = pair[0];
            }
        }
        require(latest[leg], errc::corrupt, "no valid head on log leg");
    }
    require(history.size() <= 3, errc::corrupt, "too many log generations");
    for (auto it = std::next(history.begin()); it != history.end(); ++it)
    {
        check_transition(config, std::prev(it)->second, it->second);
    }
    if (history.size() == 3)
    {
        const auto& middle = std::next(history.begin())->second;
        require(middle.floor == history.begin()->second.floor, errc::corrupt, "unreleased log bank");
        intermediate = middle.committed;
    }
    result.selected = history.rbegin()->second;
    const auto g = result.selected.generation;
    for (unsigned leg = 0; leg < config.legs; ++leg)
    {
        if (media[leg])
        {
            require(g - latest[leg] <= 1, errc::corrupt, "stale log leg");
            const auto& banks = result.generations[leg];
            const auto prior = banks[1 - g % 2];
            result.complete &= banks[g % 2] == g && prior
                               && (prior == g || (prior == g - 1 && history.at(prior).floor == result.selected.floor));
        }
    }
    return history.begin()->second;
}

head elect_blocks(const binding& config, const devices& media, inspection& result)
{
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
    for (unsigned leg = 0; leg < config.legs; ++leg)
    {
        if (media[leg])
        {
            for (auto g : result.generations[leg])
            {
                result.complete &= g == selected.generation;
            }
        }
    }
    return older.value_or(selected);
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
    std::optional<anchor> intermediate;
    const auto start = config.alignment == sector_bytes ? elect_pairs(config, media, result, intermediate)
                                                        : elect_blocks(config, media, result);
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
            codec::scan(config, *media[leg], start, selected, points, index ? visit : visitor{}, index, intermediate);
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
// A second cut must leave every valid source in place. In particular
// the only new record can be in a bank whose other half tore. Repair
// only changed sectors, newest bank first, before replacing the fallback.
void repair_bank(storage_device& device, std::uint64_t offset, const byte_buffer& wanted)
{
    const auto actual = codec::read_exact(device, offset, block_bytes);
    for (unsigned i = 0; i < block_bytes; i += sector_bytes)
    {
        const auto sector = std::span(wanted).subspan(i, sector_bytes);
        if (!std::ranges::equal(sector, std::span(actual).subspan(i, sector_bytes)))
        {
            device.write_fua(offset + i, sector);
        }
    }
}

void install(
    const binding& config,
    mirror_io& io,
    const head& value,
    bool read_back,
    const inspection* current = nullptr,
    bool append = false
)
{
    const bool paired = config.alignment == sector_bytes;
    for (unsigned phase = 0; phase < (paired && append ? 1U : 2U); ++phase)
    {
        // Genesis still formats slots in ascending address order.
        const unsigned copy = paired && value.generation > 1 ? phase ^ (value.generation & 1U) : phase;
        io.run(
            [&](storage_device& device, std::uint32_t leg)
            {
                if (!current || current->generations[leg][copy] != value.generation)
                {
                    auto bytes = codec::encode_head(config, value, leg, copy);
                    if (paired && current)
                    {
                        repair_bank(device, copy * block_bytes, bytes);
                    }
                    else
                    {
                        const auto length = paired && value.generation > 1 ? 2ULL * sector_bytes : block_bytes;
                        device.write_fua((copy + 1) * block_bytes - length, std::span(bytes).last(length));
                    }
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
    if (!current.complete)
    {
        install(config_, *io_, current.selected, true, &current);
    }
    head_ = current.selected;
    visible_ = head_.committed;
}

writer::~writer() = default;

anchor writer::append(operation type, std::span<const item> items)
{
    require(!failed_, errc::io, "log writer fenced");
    visible_ = codec::encode(config_, head_, visible_, type, items, pending_, retained_, spare_);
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
    // Both legs consumed this range. Keep the index for the flush,
    // but recycle its storage independently of any in-flight group.
    spare_.clear();
    spare_.swap(pending_[staged_]);
    ++staged_;
    failed_ = false;
}

void writer::persist(const head& next, const std::vector<byte_buffer>& body)
{
    for (std::uint32_t leg = 0; leg < config_.legs; ++leg)
    {
        require(media_[leg]->identity() == config_.roster[leg].identity, errc::unavailable, "log device changed");
    }
    if (verify_writes_)
    {
        const auto old = inspect(config_, media_);
        require(old.complete && old.selected == head_, errc::io, "log heads changed");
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
                if (!verify_writes_ && body.size() == 1 && body.front().size() <= member_transfer)
                {
                    device.write_fua(codec::physical(config_, position), body.front());
                    return;
                }
                // The flush covers the staged prefix on this same leg.
                position += staged_bytes_;
                for (const auto& bytes : std::span(body).subspan(staged_))
                {
                    device.write_range(codec::physical(config_, position), bytes);
                    position += bytes.size();
                }
                device.flush();
                if (verify_writes_)
                {
                    position = head_.committed.end;
                    for (const auto& bytes : body)
                    {
                        verify(device, codec::physical(config_, position), bytes);
                        position += bytes.size();
                    }
                }
            }
        );
    }
    install(config_, *io_, next, verify_writes_, nullptr, next.committed != head_.committed);
}

void writer::publish(head next, std::mutex* guard)
{
    next.generation = checked_add(head_.generation, 1);
    next.previous = codec::common_digest(config_, head_);
    // Append sees the old D and F throughout. In particular its size
    // limit charges both groups until publication actually finishes.
    std::vector<byte_buffer> body;
    if (next.committed != head_.committed)
    {
        body.swap(pending_);
    }
    if (guard)
    {
        guard->unlock();
    }
    try
    {
        persist(next, body);
    }
    catch (...)
    {
        if (guard)
        {
            guard->lock();
        }
        failed_ = true;
        throw;
    }
    if (guard)
    {
        guard->lock();
    }
    if (!body.empty())
    {
        staged_ = staged_bytes_ = 0;
    }
    head_ = next;
}

anchor writer::commit(std::mutex* guard)
{
    require(!failed_, errc::io, "log writer fenced");
    if (!pending_.empty())
    {
        auto next = head_;
        next.committed = visible_;
        publish(next, guard);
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
