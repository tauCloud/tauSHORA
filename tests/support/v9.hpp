#pragma once
// Sparse native member images. Only written pages occupy memory. A cut shares
// durable pages until either copy writes them and drops all volatile adapters.
#include "fixtures.hpp"

#include <array>
#include <map>

namespace tau::shora::test
{
inline constexpr std::uint32_t hc620_physical = 51632, hc620_logical = 51628;
inline constexpr auto hc620_cmr = 134144_MiB;
inline constexpr physical_geometry hc620_geometry{4096, 65536, 65536, 0, 0};

struct v9_media
{
    static constexpr auto page_size = 4_KiB;
    using page = std::array<std::uint8_t, page_size>;
    std::string identity;
    std::uint64_t bytes;
    bool online = true;
    std::map<std::uint64_t, std::shared_ptr<page>> pages;
    physical_geometry geometry{};
    std::vector<physical_zone> zones;

    v9_media(std::string name, std::uint64_t length)
        : identity(std::move(name))
        , bytes(length)
    {
    }

    v9_media(std::string name, physical_geometry g, std::uint32_t count)
        : identity(std::move(name))
        , bytes(checked_mul(count, checked_mul(g.zone_blocks, g.block_size)))
        , geometry(g)
        , zones(count)
    {
        g.validate();
    }

    void bounds(std::uint64_t offset, std::size_t count) const
    {
        require(online, errc::unavailable, "sparse member offline");
        require(offset <= bytes && count <= bytes - offset, errc::bounds, "sparse image range");
    }

    void overwrite(std::uint64_t offset, std::span<const std::uint8_t> data)
    {
        bounds(offset, data.size());
        while (!data.empty())
        {
            const auto at = offset % page_size;
            const auto n = std::min(page_size - at, data.size());
            if (!zones.empty() && n == page_size && std::ranges::all_of(data.first(n), [](auto b) { return b == 0; }))
            {
                // A regular all-zero write still advances the physical WP
                // and crosses the normal barrier. Only elide the durable bytes.
                pages.erase(offset / page_size);
                offset += n;
                data = data.subspan(n);
                continue;
            }
            auto& ptr = pages[offset / page_size];
            if (!ptr)
            {
                ptr = std::make_shared<page>();
            }
            else if (ptr.use_count() > 1)
            {
                ptr = std::make_shared<page>(*ptr);
            }
            std::ranges::copy(data.first(n), std::span(*ptr).subspan(at).begin());
            offset += n;
            data = data.subspan(n);
        }
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const
    {
        bounds(offset, length);
        byte_buffer out(length);
        for (auto it = pages.lower_bound(offset / page_size); it != pages.end(); ++it)
        {
            const auto at = it->first * page_size;
            if (at >= offset + length)
            {
                break;
            }
            const auto start = std::max(at, offset);
            const auto end = std::min(at + page_size, offset + length);
            std::ranges::copy(
                std::span(*it->second).subspan(start - at, end - start),
                std::span(out).subspan(start - offset).begin()
            );
        }
        return out;
    }

    void corrupt(std::uint64_t offset)
    {
        auto data = read(offset, 1);
        data[0] ^= 1;
        overwrite(offset, data);
    }
};

// Same fault points as memory_device. FUA supersedes any older overlapping
// cached writes, but leaves other dirty data volatile until a barrier.
class v9_device final : public storage_device
{
    struct pending
    {
        std::uint64_t offset;
        byte_buffer payload;
        std::shared_ptr<const byte_buffer> zeros{};

        const byte_buffer& data() const
        {
            return zeros ? *zeros : payload;
        }
    };

    std::map<std::size_t, std::shared_ptr<const byte_buffer>> zeros_;
    std::vector<pending> cache_;
    std::shared_ptr<v9_media> image_;
    std::shared_ptr<simulation_scheduler> scheduler_;

    void discard(std::uint64_t offset, std::size_t n)
    {
        std::vector<pending> keep;
        for (auto& p : cache_)
        {
            const auto end = p.offset + p.data().size();
            if (end <= offset || p.offset >= offset + n)
            {
                keep.push_back(std::move(p));
                continue;
            }
            if (p.offset < offset)
            {
                keep.push_back(
                    {p.offset, {p.data().begin(), p.data().begin() + static_cast<std::ptrdiff_t>(offset - p.offset)}}
                );
            }
            if (end > offset + n)
            {
                keep.push_back(
                    {offset + n,
                     {p.data().begin() + static_cast<std::ptrdiff_t>(offset + n - p.offset), p.data().end()}}
                );
            }
        }
        cache_ = std::move(keep);
    }

    void submit(std::uint64_t offset, std::span<const std::uint8_t> data, bool fua)
    {
        require(data.size() <= member_transfer, errc::bounds, "oversized sparse I/O");
        if (before_write)
        {
            before_write();
        }
        const std::scoped_lock lock(scheduler_->mutex);
        image_->bounds(offset, data.size());
        const auto fault = begin((fua ? ":fua:" : ":write:") + std::to_string(offset));
        byte_buffer damaged;
        if (silent && silent->event + 1 == scheduler_->events)
        {
            damaged.assign(data.begin(), data.end());
            damaged[silent->byte % damaged.size()] ^= 1;
            data = damaged;
        }
        write_bytes += data.size();
        if (observe_write)
        {
            observe_write(offset, data.size());
        }
        if (fua)
        {
            discard(offset, data.size());
        }
        if (fault && torn(fault))
        {
            image_->overwrite(offset, data.first(prefix(*fault, data.size())));
            throw power_cut_event();
        }
        if (fua)
        {
            image_->overwrite(offset, data);
        }
        else if (!image_->zones.empty() && std::ranges::all_of(data, [](auto b) { return b == 0; }))
        {
            // A stream of zeroes may fill the entire last zone before
            // a barrier. Share immutable bytes, keeping one independently
            // droppable pending write per real member command.
            auto& zeros = zeros_[data.size()];
            if (!zeros)
            {
                zeros = std::make_shared<const byte_buffer>(data.size());
            }
            cache_.push_back({offset, {}, zeros});
        }
        else
        {
            cache_.push_back({offset, {data.begin(), data.end()}});
        }
        if (fault)
        {
            throw power_cut_event();
        }
    }

public:
    bool fail_reads = false;
    mutable std::uint64_t read_bytes = 0, reads = 0;
    std::uint64_t write_bytes = 0;
    std::function<void(std::uint64_t, std::span<const std::uint8_t>)> observe_read{};
    std::function<void(std::uint64_t, std::size_t)> before_read{};
    std::function<void()> before_write{};
    std::function<void(std::uint64_t, std::size_t)> observe_write{};
    // Allow member delays to overlap outside the shared scheduler lock.
    std::function<void()> before_barrier{};

    // The device reports success for this write but stores a flipped bit.
    struct damage
    {
        std::size_t event = 0, byte = 0;
    };

    std::optional<damage> silent{};

    v9_device(std::shared_ptr<v9_media> image, std::shared_ptr<simulation_scheduler> scheduler)
        : image_(std::move(image))
        , scheduler_(std::move(scheduler))
    {
    }

    const std::string& identity() const override
    {
        return image_->identity;
    }

    std::uint64_t size() const override
    {
        return image_->bytes;
    }

    std::uint32_t physical_block_size() const override
    {
        return 512;
    }

    std::optional<fault_plan> begin(const std::string& operation) const
    {
        auto fault = scheduler_->next(identity() + operation);
        if (fault && fault->fault == fault_kind::io_error)
        {
            throw error(errc::io, "injected sparse member I/O failure");
        }
        if (fault && fault->fault == fault_kind::crash_before)
        {
            throw power_cut_event();
        }
        return fault;
    }

    static bool torn(const std::optional<fault_plan>& f)
    {
        return f && (f->fault == fault_kind::torn || f->fault == fault_kind::dropped);
    }

    static std::size_t prefix(const fault_plan& f, std::size_t n)
    {
        return f.fault == fault_kind::torn ? std::min(n, f.tear_bytes) : 0;
    }

    byte_buffer read(std::uint64_t offset, std::size_t n) const override
    {
        require(n <= member_transfer, errc::bounds, "oversized sparse I/O");
        if (before_read)
        {
            before_read(offset, n);
        }
        const std::scoped_lock lock(scheduler_->mutex);
        require(!fail_reads, errc::io, "injected sparse member read failure");
        auto out = image_->read(offset, n);
        read_bytes += n;
        ++reads;
        for (const auto& p : cache_)
        {
            const auto start = std::max(offset, p.offset);
            const auto end = std::min(offset + n, p.offset + p.data().size());
            if (start < end)
            {
                std::ranges::copy(
                    std::span(p.data()).subspan(start - p.offset, end - start),
                    std::span(out).subspan(start - offset).begin()
                );
            }
        }
        if (observe_read)
        {
            observe_read(offset, out);
        }
        return out;
    }

    // Skip only holes. Every candidate range still passes through read()
    // so overlapping cached writes, including a newer zero, remain visible.
    bool is_zero(std::uint64_t offset, std::uint64_t length) const override
    {
        const std::scoped_lock lock(scheduler_->mutex);
        image_->bounds(offset, length);
        auto empty = [&](std::uint64_t at, std::uint64_t n)
        {
            const auto start = std::max(offset, at);
            const auto end = std::min(offset + length, at + n);
            return start >= end || std::ranges::all_of(read(start, end - start), [](auto b) { return b == 0; });
        };
        for (auto it = image_->pages.lower_bound(offset / v9_media::page_size); it != image_->pages.end(); ++it)
        {
            const auto at = it->first * v9_media::page_size;
            if (at >= offset + length)
            {
                break;
            }
            if (!empty(at, v9_media::page_size))
            {
                return false;
            }
        }
        return std::ranges::all_of(cache_, [&](const auto& p) { return empty(p.offset, p.data().size()); });
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        submit(offset, data, false);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        if (before_barrier)
        {
            before_barrier();
        }
        submit(offset, data, true);
    }

    void flush() override
    {
        if (before_barrier)
        {
            before_barrier();
        }
        const std::scoped_lock lock(scheduler_->mutex);
        image_->bounds(0, 0);
        const auto fault = begin(":flush");
        if (fault && torn(fault))
        {
            if (!cache_.empty())
            {
                const auto& p = cache_.front();
                image_->overwrite(p.offset, std::span(p.data()).first(prefix(*fault, p.data().size())));
                cache_.erase(cache_.begin());
            }
            throw power_cut_event();
        }
        for (const auto& p : cache_)
        {
            image_->overwrite(p.offset, p.data());
        }
        cache_.clear();
        zeros_.clear();
        if (fault)
        {
            throw power_cut_event();
        }
    }

    bool dirty() const
    {
        const std::scoped_lock lock(scheduler_->mutex);
        return !cache_.empty();
    }

    void cut_into(v9_media& target, power_cut_policy policy, std::uint64_t seed) const
    {
        const std::scoped_lock lock(scheduler_->mutex);
        std::mt19937_64 rng(seed);
        const auto whole = rng() % (cache_.size() + 1);
        for (std::size_t i = 0; i < cache_.size(); ++i)
        {
            const auto& p = cache_[i];
            auto n = p.data().size();
            if (policy == power_cut_policy::drop_all || (policy == power_cut_policy::random_subset && rng() % 2 == 0))
            {
                continue;
            }
            if (policy == power_cut_policy::prefix && i >= whole)
            {
                n = i == whole ? (rng() % (n / 512 + 1)) * 512 : 0;
            }
            target.overwrite(p.offset, std::span(p.data()).first(n));
        }
    }
};

class v9_zoned final : public zoned_device
{
    std::shared_ptr<v9_media> image_;
    std::shared_ptr<simulation_scheduler> scheduler_;

    void publish(std::uint32_t index, physical_zone next, const char* op)
    {
        const auto& g = geometry();
        if (g.max_open || g.max_active)
        {
            std::size_t opened = 0;
            std::size_t active = 0;
            for (std::size_t i = 0; i < image_->zones.size(); ++i)
            {
                auto state = i == index ? next.state : image_->zones[i].state;
                const bool open = state == zone_state::implicit_open || state == zone_state::explicit_open;
                opened += open;
                active += open || state == zone_state::closed;
            }
            require(
                (!g.max_open || opened <= g.max_open) && (!g.max_active || active <= g.max_active),
                errc::resource,
                "sparse zone limits"
            );
        }
        const auto fault = data.begin(op);
        auto& current = image_->zones[index];
        if (fault && v9_device::torn(fault))
        {
            if (next.wp > current.wp)
            {
                current.wp += v9_device::prefix(*fault, next.wp - current.wp) / g.block_size * g.block_size;
                current.state = current.wp == g.capacity_blocks * g.block_size ? zone_state::full
                                : current.wp                                   ? zone_state::closed
                                                                               : zone_state::empty;
            }
            throw power_cut_event();
        }
        current = next;
        if (fault)
        {
            throw power_cut_event();
        }
    }

    void submit(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool fua)
    {
        require(bytes.size() <= member_transfer, errc::bounds, "oversized sparse I/O");
        const std::scoped_lock lock(scheduler_->mutex);
        const auto& g = geometry();
        image_->bounds(offset, bytes.size());
        require(
            !bytes.empty() && offset % g.block_size == 0 && bytes.size() % g.block_size == 0,
            errc::invalid,
            "unaligned sparse write"
        );
        const auto zone = g.zone_blocks * g.block_size;
        const auto capacity = g.capacity_blocks * g.block_size;
        const auto index = static_cast<std::uint32_t>(offset / zone);
        auto next = image_->zones.at(index);
        require(
            next.wp == offset % zone && next.wp < capacity && bytes.size() <= capacity - next.wp,
            errc::bounds,
            "sparse write pointer"
        );
        next.wp += bytes.size();
        if (next.wp == capacity)
        {
            next.state = zone_state::full;
        }
        else if (next.state != zone_state::explicit_open)
        {
            next.state = zone_state::implicit_open;
        }
        publish(index, next, ":advance-wp");
        if (fua)
        {
            data.write_fua(offset, bytes);
        }
        else
        {
            data.write(offset, bytes);
        }
    }

public:
    v9_device data;

    v9_zoned(std::shared_ptr<v9_media> image, std::shared_ptr<simulation_scheduler> scheduler)
        : image_(std::move(image))
        , scheduler_(std::move(scheduler))
        , data(image_, scheduler_)
    {
    }

    const std::string& identity() const override
    {
        return data.identity();
    }

    std::uint64_t size() const override
    {
        return data.size();
    }

    const physical_geometry& geometry() const override
    {
        return image_->geometry;
    }

    std::vector<physical_zone> report_zones() const override
    {
        const std::scoped_lock lock(scheduler_->mutex);
        image_->bounds(0, 0);
        return image_->zones;
    }

    physical_zone report_zone(std::uint32_t index) const override
    {
        const std::scoped_lock lock(scheduler_->mutex);
        image_->bounds(0, 0);
        return image_->zones.at(index);
    }

    byte_buffer read(std::uint64_t offset, std::size_t n) const override
    {
        return data.read(offset, n);
    }

    bool is_zero(std::uint64_t offset, std::uint64_t length) const override
    {
        return data.is_zero(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        submit(offset, bytes, false);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        submit(offset, bytes, true);
    }

    void flush() override
    {
        data.flush();
    }

    void manage_zone(std::uint32_t index, zone_op op) override
    {
        const std::scoped_lock lock(scheduler_->mutex);
        auto next = report_zone(index);
        switch (op)
        {
            case zone_op::open:
                require(next.state != zone_state::full, errc::invalid, "opening full zone");
                next.state = zone_state::explicit_open;
                break;
            case zone_op::close:
                if (next.state == zone_state::implicit_open || next.state == zone_state::explicit_open)
                {
                    next.state = next.wp ? zone_state::closed : zone_state::empty;
                }
                break;
            case zone_op::reset:
                data.flush();
                next = {};
                break;
            case zone_op::finish:
                data.flush();
                next = {geometry().capacity_blocks * geometry().block_size, zone_state::full};
                break;
            default:
                throw error(errc::unsupported, "unsupported sparse command");
        }
        publish(index, next, ":zone-management");
    }
};

struct v9_rig
{
    struct metadata_set
    {
        raid_config config{};
        std::vector<std::shared_ptr<v9_media>> media;
        std::shared_ptr<simulation_scheduler> scheduler;
        std::vector<std::shared_ptr<storage_device>> devices;
        std::vector<std::shared_ptr<v9_device>> simulated;

        checkpoint_store create()
        {
            return checkpoint_store::create(devices, config, "sparse-pool");
        }
    } metadata;

    std::vector<std::shared_ptr<v9_media>> media;
    std::vector<std::shared_ptr<zoned_device>> devices;
    std::vector<std::shared_ptr<v9_zoned>> simulated;
    std::map<std::uint32_t, stripe_replacement> replacements;
    // Replacement media follow the original members. Their slot numbers
    // identify which original they replace, independent of restart order.
    std::map<std::size_t, std::uint32_t> replacement_slots;

    explicit v9_rig(
        raid_config config,
        std::uint32_t physical = hc620_physical,
        std::uint64_t cmr = hc620_cmr,
        physical_geometry geometry = hc620_geometry
    )
    {
        metadata.config = config;
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            auto id = "disk-" + std::to_string(i);
            metadata.media.push_back(std::make_shared<v9_media>(id, cmr));
            media.push_back(std::make_shared<v9_media>(id, geometry, physical));
        }
        restart();
    }

    v9_rig(v9_rig&&) = default;
    v9_rig& operator=(v9_rig&&) = default;
    v9_rig& operator=(const v9_rig&) = delete;
    ~v9_rig() = default;

    v9_rig(const v9_rig& source)
    {
        const std::scoped_lock lock(source.metadata.scheduler->mutex);
        metadata.config = source.metadata.config;
        replacement_slots = source.replacement_slots;
        for (const auto& m : source.metadata.media)
        {
            metadata.media.push_back(std::make_shared<v9_media>(*m));
        }
        for (const auto& m : source.media)
        {
            media.push_back(std::make_shared<v9_media>(*m));
        }
        restart();
    }

    void attach(std::size_t i)
    {
        metadata.simulated[i] = std::make_shared<v9_device>(metadata.media[i], metadata.scheduler);
        simulated[i] = std::make_shared<v9_zoned>(media[i], metadata.scheduler);
        metadata.devices.push_back(metadata.simulated[i]);
        devices.push_back(simulated[i]);
        if (replacement_slots.contains(i))
        {
            replacements.emplace(replacement_slots.at(i), stripe_replacement{metadata.simulated[i], simulated[i]});
        }
    }

    stripe_replacement add_replacement(std::uint32_t slot)
    {
        require(
            slot < metadata.config.members
                && std::ranges::none_of(
                    replacement_slots,
                    [slot](const auto& e) { return e.second == slot; }
                ),
            errc::invalid,
            "invalid replacement slot"
        );
        auto id = "replacement-" + std::to_string(slot);
        const auto i = media.size();
        replacement_slots.emplace(i, slot);
        metadata.media.push_back(std::make_shared<v9_media>(id, metadata.media[slot]->bytes));
        media.push_back(
            std::make_shared<v9_media>(id, media[slot]->geometry, static_cast<std::uint32_t>(media[slot]->zones.size()))
        );
        metadata.simulated.resize(media.size());
        simulated.resize(media.size());
        attach(i);
        return replacements.at(slot);
    }

    void restart(const std::set<std::uint32_t>& missing = {}, const std::set<std::uint32_t>& missing_replacements = {})
    {
        metadata.scheduler = std::make_shared<simulation_scheduler>();
        metadata.devices.clear();
        devices.clear();
        replacements.clear();
        metadata.simulated.assign(media.size(), nullptr);
        simulated.assign(media.size(), nullptr);
        for (std::uint32_t i = 0; i < media.size(); ++i)
        {
            if (replacement_slots.contains(i) ? missing_replacements.contains(replacement_slots.at(i))
                                              : missing.contains(i))
            {
                continue;
            }
            attach(i);
        }
    }

    v9_rig fork(power_cut_policy policy, std::uint64_t seed = 0) const
    {
        const std::scoped_lock lock(metadata.scheduler->mutex);
        v9_rig out(*this);
        for (std::size_t i = 0; i < media.size(); ++i)
        {
            if (simulated[i])
            {
                metadata.simulated[i]->cut_into(*out.metadata.media[i], policy, device_seed(seed, 0, i));
                simulated[i]->data.cut_into(*out.media[i], policy, device_seed(seed, 1, i));
            }
        }
        return out;
    }

    std::unique_ptr<stripe_array> create(
        std::uint32_t logical = hc620_logical,
        std::uint32_t unit = 64_KiB,
        array_options options = {}
    )
    {
        options.format_version = 9;
        return std::make_unique<stripe_array>(metadata.create(), devices, logical, unit, false, options);
    }

    std::unique_ptr<stripe_array> open(bool writable = true, const array_options& options = {})
    {
        return std::make_unique<stripe_array>(checkpoint_store::assemble(metadata.devices, writable), devices, options);
    }
};
} // namespace tau::shora::test
