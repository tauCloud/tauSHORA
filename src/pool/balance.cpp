#include <tau/shora/pool/pool.hpp>

#include <algorithm>

namespace tau::shora
{
std::uint32_t storage_pool::directory_version() const
{
    std::scoped_lock lock(mutex_);
    return state_.version;
}

std::optional<pool_balance> storage_pool::balance_status() const
{
    std::scoped_lock lock(mutex_);
    return state_.balance;
}

std::vector<std::string> storage_pool::movable_volumes() const
{
    std::vector<std::string> result;
    for (const auto& [name, v] : state_.volumes)
    {
        (void)v;
        auto owner = volume_leases_.find(name);
        if (owner != volume_leases_.end() && !owner->second.expired() && stable_views_.at(name))
        {
            continue;
        }
        result.push_back(name);
    }
    return result;
}

std::optional<pool_balance_plan> storage_pool::balance_plan_locked(const std::vector<std::string>& scope) const
{
    require(!state_.move, errc::resource, "a zone migration is already active");
    std::vector<std::uint32_t> counts(state_.groups.size());
    for (const auto& [name, v] : state_.volumes)
    {
        (void)name;
        for (const auto& x : v.extents)
        {
            ++counts[x.group];
        }
    }
    std::optional<pool_balance_plan> best;
    std::int64_t best_gain = 0;
    std::int64_t best_denominator = 1;
    std::uint64_t best_bytes = 0;
    // A move must strictly reduce sum(assigned_zones^2 / group_data_zones).
    // Comparing rational gains avoids floating-point ties and oscillation.
    for (const auto& name : scope)
    {
        const auto& v = volume(name);
        for (std::uint32_t z = 0; z < v.extents.size(); ++z)
        {
            auto source = v.extents[z].group;
            const auto& from = state_.groups[source];
            (void)attached(source);
            for (std::uint32_t target = 0; target < state_.groups.size(); ++target)
            {
                const auto& to = state_.groups[target];
                if (source == target || !compatible(from, to) || counts[target] >= to.zones)
                {
                    continue;
                }
                (void)attached(target);
                auto gain = (2 * static_cast<std::int64_t>(counts[source]) - 1) * to.zones
                            - (2 * static_cast<std::int64_t>(counts[target]) + 1) * from.zones;
                auto denominator = static_cast<std::int64_t>(from.zones) * to.zones;
                if (gain <= 0 || (best && gain * best_denominator < best_gain * denominator))
                {
                    continue;
                }
                auto zone = report(v.extents[z]);
                auto blocks = zone.wp - zone.start;
                auto bytes = checked_mul(blocks, from.block_size);
                if (best && gain * best_denominator == best_gain * denominator && bytes >= best_bytes)
                {
                    continue;
                }
                best = pool_balance_plan{state_.sequence, blocks, name, z, source, target};
                best_gain = gain;
                best_denominator = denominator;
                best_bytes = bytes;
            }
        }
    }
    return best;
}

std::optional<pool_balance_plan> storage_pool::balance_plan() const
{
    std::scoped_lock lock(mutex_);
    return balance_plan_locked(state_.balance ? state_.balance->volumes : movable_volumes());
}

void storage_pool::balance_writable() const
{
    can_modify();
    for (std::uint32_t i = 0; i < attached_.size(); ++i)
    {
        const auto& array = attached(i).array;
        require(
            array->writable() && !array->rebuild_status(),
            errc::resource,
            "balance requires writable groups without member replacement"
        );
    }
}

bool storage_pool::begin_balance(std::uint64_t sequence, const volume_leases& leases, bool paused)
{
    std::scoped_lock lock(mutex_);
    balance_writable();
    require(sequence == state_.sequence, errc::resource, "pool catalog sequence changed");
    require(!state_.balance && !state_.move, errc::resource, "pool already has balance or migration work");
    auto scope = movable_volumes();
    for (const auto& name : scope)
    {
        auto token = leases.find(name);
        authorize_volume(name, token == leases.end() ? std::shared_ptr<void>{} : token->second);
    }
    if (!balance_plan_locked(scope))
    {
        return false;
    }
    auto next = state_;
    next.balance = pool_balance{checked_add(state_.sequence, 1), 0, paused, std::move(scope)};
    commit(std::move(next));
    return true;
}

bool storage_pool::step_balance(std::size_t max_bytes, const volume_leases& leases)
{
    std::scoped_lock lock(mutex_);
    balance_writable();
    const auto& campaign = require_value(state_.balance, errc::invalid, "no pool balance campaign");
    require(max_bytes >= 4096 && max_bytes <= 1_MiB, errc::bounds, "invalid balance copy budget");
    if (campaign.paused)
    {
        return false;
    }
    if (state_.move)
    {
        (void)step_move_locked(max_bytes);
        return false;
    }
    auto plan = balance_plan_locked(campaign.volumes);
    if (!plan)
    {
        auto next = state_;
        next.balance.reset();
        commit(std::move(next));
        return true;
    }
    auto token = leases.find(plan->volume);
    begin_move_locked(
        plan->volume,
        plan->zone,
        state_.groups[plan->target].id,
        token == leases.end() ? std::shared_ptr<void>{} : token->second,
        false
    );
    return false;
}

void storage_pool::pause_balance(std::uint64_t epoch, bool paused)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    const auto& campaign = require_value(state_.balance, errc::resource, "balance epoch changed or completed");
    require(campaign.epoch == epoch, errc::resource, "balance epoch changed or completed");
    if (campaign.paused == paused)
    {
        return;
    }
    auto next = state_;
    require_value(next.balance, errc::resource, "balance epoch changed or completed").paused = paused;
    if (next.move)
    {
        next.move->paused = paused;
    }
    commit(std::move(next));
}

void storage_pool::cancel_balance(std::uint64_t epoch)
{
    std::scoped_lock lock(mutex_);
    can_modify();
    require(state_.balance && state_.balance->epoch == epoch, errc::resource, "balance epoch changed or completed");
    auto next = state_;
    next.balance.reset();
    next.move.reset();
    commit(std::move(next));
    scan_ = {};
}
} // namespace tau::shora
