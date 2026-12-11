#pragma once
#include <tau/shora/base/base.hpp>
#include <tau/shora/base/ranked_mutex.hpp>

#include <mutex>
#include <utility>

namespace tau::shora
{
// Physical band ownership of one native array (RFC 0023 4.8 B1, 5.4; lock L6).
//
// Every band has a live owner (the in-memory zone table), a durable owner (the state recovery would
// assemble: the durable checkpoint with every durable journal transaction of its epoch replayed) and a
// count of I/O pins. Rule B1: a band is reset or reused only when neither view owns it and nothing is
// pinned on it. Remap targets and maintenance scratch (`scratch_owner`) may take any free band; a zone's
// first band leaves free the reserved spares those do not hold yet, so foreground allocation never takes
// the last spare and a remap always finds one (5.4, S1-13).
class band_allocator
{
public:
    static constexpr std::uint32_t no_owner = UINT32_MAX;
    // Owner of a maintenance scratch band; logical zone numbers own every other band.
    static constexpr std::uint32_t scratch_owner = UINT32_MAX - 1;

    enum class purpose : std::uint8_t
    {
        zone,  // a zone's first band: keeps the reserved spares
        spare, // a remap or a maintenance scratch band: may take them
    };

    // Every band free: unowned in both views and unpinned.
    void reset(std::uint32_t bands, std::uint32_t reserved_spares);
    void set_reserved_spares(std::uint32_t spares);
    // Records a band that both views assign to `owner` (assembly).
    status adopt(std::uint32_t band, std::uint32_t owner);
    // The lowest free band, now live-owned by `owner`; errc::no_space when none may be taken. A zone's first
    // band needs more free bands than `reserved_spares` minus the scratch-owned bands.
    result<std::uint32_t> allocate(purpose why, std::uint32_t owner);
    // Moves live ownership of `band` from `from` to `to`; either may be no_owner.
    status transfer(std::uint32_t band, std::uint32_t from, std::uint32_t to);
    // A commit holding the live owners, a journal transaction or a checkpoint, became durable (4.4).
    // Costs O(bands changed since). Only while no captured transaction is in flight.
    void durable();

    // The live owner, at capture time, of every band whose owner changed since the previous capture or
    // durable() (S1-11).
    struct captured_owners
    {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> owners;
    };

    // Under L4 exclusive: what the transaction being captured records. Owners that change afterwards
    // belong to the next capture.
    captured_owners capture();
    // That transaction became durable: its owners, and only its, become the durable ones (4.4).
    void durable(const captured_owners& captured);
    // That transaction is superseded by a checkpoint: its bands count as changed again, so the
    // checkpoint's durable() covers them.
    void restore(const captured_owners& captured);
    status pin(std::uint32_t band);
    void unpin(std::uint32_t band);
    // B1: unowned in both views and unpinned.
    bool reclaimable(std::uint32_t band) const;
    // Pins `band` if it is reclaimable, atomically, so no allocation takes it while it is reset.
    bool claim(std::uint32_t band);
    bool pinned(std::uint32_t band) const;
    std::uint32_t live_owner(std::uint32_t band) const;
    std::uint32_t durable_owner(std::uint32_t band) const;
    std::uint32_t free_bands() const;
    // Unowned bands that are pinned: claimed by a reclaim to reset them, or still read by a request that pinned
    // them before their release (6.2). Free again once that reset or read ends.
    std::uint32_t claimed() const;

private:
    struct entry
    {
        std::uint32_t live = no_owner, durable = no_owner, pins = 0;
        bool changed = false;
    };

    bool is_free(const entry& e) const
    {
        return e.live == no_owner && e.durable == no_owner && e.pins == 0;
    }

    // Applies `change` to the band's entry and keeps free_ exact.
    template <class F>
    void update(std::uint32_t band, F&& change);

    mutable ranked_mutex mutex_{lock_rank::bands};
    std::vector<entry> entries_;
    std::vector<std::uint32_t> changed_; // bands whose live owner changed since durable()
    std::uint32_t reserved_ = 0, free_ = 0;
    std::uint32_t spares_ = 0; // bands live-owned by scratch_owner: reserved spares in use
};

// Holds an I/O pin on a band for its lifetime; reclaim skips pinned bands (B1). no_owner, which is
// also the array's "no band", pins nothing. A default-constructed or moved-from pin is empty.
class band_pin
{
public:
    band_pin() = default;

    band_pin(band_allocator& bands, std::uint32_t band)
        : bands_(&bands)
        , band_(band)
    {
        if (band != band_allocator::no_owner)
        {
            value_or_throw(bands.pin(band));
        }
    }

    band_pin(const band_pin&) = delete;
    band_pin& operator=(const band_pin&) = delete;

    band_pin(band_pin&& other) noexcept
        : bands_(std::exchange(other.bands_, nullptr))
        , band_(std::exchange(other.band_, band_allocator::no_owner))
    {
    }

    band_pin& operator=(band_pin&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            bands_ = std::exchange(other.bands_, nullptr);
            band_ = std::exchange(other.band_, band_allocator::no_owner);
        }
        return *this;
    }

    ~band_pin()
    {
        reset();
    }

    // Releases the pin now; the pin is empty afterwards.
    void reset() noexcept
    {
        if (bands_ != nullptr)
        {
            bands_->unpin(band_);
            bands_ = nullptr;
            band_ = band_allocator::no_owner;
        }
    }

    bool empty() const noexcept
    {
        return bands_ == nullptr;
    }

private:
    band_allocator* bands_ = nullptr;
    std::uint32_t band_ = band_allocator::no_owner;
};
} // namespace tau::shora
