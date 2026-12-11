#include <tau/shora/array/band_allocator.hpp>

#include <algorithm>

namespace tau::shora
{
template <class F>
void band_allocator::update(std::uint32_t band, F&& change)
{
    auto& e = entries_[band];
    const bool was_free = is_free(e);
    const auto live = e.live;
    std::forward<F>(change)(e);
    spares_ = spares_ - static_cast<std::uint32_t>(live == scratch_owner)
              + static_cast<std::uint32_t>(e.live == scratch_owner);
    if (e.live != live && !e.changed)
    {
        e.changed = true;
        changed_.push_back(band);
    }
    free_ = free_ - static_cast<std::uint32_t>(was_free) + static_cast<std::uint32_t>(is_free(e));
}

void band_allocator::reset(std::uint32_t bands, std::uint32_t reserved_spares)
{
    std::scoped_lock lock(mutex_);
    entries_.assign(bands, entry{});
    changed_.clear();
    reserved_ = reserved_spares;
    free_ = bands;
    spares_ = 0;
}

void band_allocator::set_reserved_spares(std::uint32_t spares)
{
    std::scoped_lock lock(mutex_);
    reserved_ = spares;
}

status band_allocator::adopt(std::uint32_t band, std::uint32_t owner)
{
    std::scoped_lock lock(mutex_);
    if (band >= entries_.size() || owner == no_owner || entries_[band].live != no_owner
        || entries_[band].durable != no_owner)
    {
        return fail(errc::corrupt, "native band ownership conflict");
    }
    // Both views agree, so durable() has nothing to publish for it.
    auto& e = entries_[band];
    free_ -= static_cast<std::uint32_t>(is_free(e));
    e.live = owner;
    e.durable = owner;
    return {};
}

result<std::uint32_t> band_allocator::allocate(purpose why, std::uint32_t owner)
{
    std::scoped_lock lock(mutex_);
    if (owner == no_owner)
    {
        return fail(errc::invalid, "a band allocation needs an owner");
    }
    // A first band never takes a reserved spare that no remap or scratch holds yet (5.4).
    if (free_ == 0 || (why == purpose::zone && free_ <= reserved_ - std::min(reserved_, spares_)))
    {
        return fail(errc::no_space, "no spare physical band");
    }
    for (std::uint32_t band = 0; band < entries_.size(); ++band)
    {
        if (is_free(entries_[band]))
        {
            update(band, [owner](entry& e) { e.live = owner; });
            return band;
        }
    }
    return fail(errc::corrupt, "band allocator lost its free count");
}

status band_allocator::transfer(std::uint32_t band, std::uint32_t from, std::uint32_t to)
{
    std::scoped_lock lock(mutex_);
    if (band >= entries_.size() || entries_[band].live != from
        || (from == no_owner && entries_[band].durable != no_owner && entries_[band].durable != to))
    {
        return fail(errc::corrupt, "native band ownership conflict");
    }
    update(band, [to](entry& e) { e.live = to; });
    return {};
}

void band_allocator::durable()
{
    std::scoped_lock lock(mutex_);
    for (auto band : changed_)
    {
        update(
            band,
            [](entry& e)
            {
                // No checkpoint records maintenance scratch: it is never durably owned.
                e.durable = e.live == scratch_owner ? no_owner : e.live;
                e.changed = false;
            }
        );
    }
    changed_.clear();
}

band_allocator::captured_owners band_allocator::capture()
{
    std::scoped_lock lock(mutex_);
    captured_owners captured;
    captured.owners.reserve(changed_.size());
    for (auto band : changed_)
    {
        auto& e = entries_[band];
        captured.owners.emplace_back(band, e.live);
        e.changed = false;
    }
    changed_.clear();
    return captured;
}

void band_allocator::durable(const captured_owners& captured)
{
    std::scoped_lock lock(mutex_);
    for (const auto& [band, owner] : captured.owners)
    {
        // No checkpoint records maintenance scratch: it is never durably owned.
        update(band, [owner](entry& e) { e.durable = owner == scratch_owner ? no_owner : owner; });
    }
}

void band_allocator::restore(const captured_owners& captured)
{
    std::scoped_lock lock(mutex_);
    for (const auto& [band, owner] : captured.owners)
    {
        (void)owner;
        auto& e = entries_[band];
        if (!e.changed)
        {
            e.changed = true;
            changed_.push_back(band);
        }
    }
}

bool band_allocator::claim(std::uint32_t band)
{
    std::scoped_lock lock(mutex_);
    if (band >= entries_.size() || !is_free(entries_[band]))
    {
        return false;
    }
    update(band, [](entry& e) { ++e.pins; });
    return true;
}

bool band_allocator::pinned(std::uint32_t band) const
{
    std::scoped_lock lock(mutex_);
    return band < entries_.size() && entries_[band].pins != 0;
}

status band_allocator::pin(std::uint32_t band)
{
    std::scoped_lock lock(mutex_);
    if (band >= entries_.size())
    {
        return fail(errc::bounds, "pinned band out of range");
    }
    update(band, [](entry& e) { ++e.pins; });
    return {};
}

void band_allocator::unpin(std::uint32_t band)
{
    std::scoped_lock lock(mutex_);
    if (band < entries_.size() && entries_[band].pins)
    {
        update(band, [](entry& e) { --e.pins; });
    }
}

bool band_allocator::reclaimable(std::uint32_t band) const
{
    std::scoped_lock lock(mutex_);
    return band < entries_.size() && is_free(entries_[band]);
}

std::uint32_t band_allocator::live_owner(std::uint32_t band) const
{
    std::scoped_lock lock(mutex_);
    return band < entries_.size() ? entries_[band].live : no_owner;
}

std::uint32_t band_allocator::durable_owner(std::uint32_t band) const
{
    std::scoped_lock lock(mutex_);
    return band < entries_.size() ? entries_[band].durable : no_owner;
}

std::uint32_t band_allocator::free_bands() const
{
    std::scoped_lock lock(mutex_);
    return free_;
}

std::uint32_t band_allocator::claimed() const
{
    std::scoped_lock lock(mutex_);
    return static_cast<std::uint32_t>(std::ranges::count_if(
        entries_,
        [](const entry& e) { return e.live == no_owner && e.durable == no_owner && e.pins != 0; }
    ));
}
} // namespace tau::shora
