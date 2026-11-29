#include <tau/shora/pool/pool.hpp>

namespace tau::shora
{
std::unique_lock<std::mutex> storage_pool::lock_block_transaction() const
{
    return std::unique_lock(block_transaction_mutex_);
}

stripe_group_info storage_pool::group_members(std::uint32_t group) const
{
    std::scoped_lock lock(mutex_);
    return attached(group).array->group_info();
}

std::optional<stripe_rebuild> storage_pool::group_rebuild_status(std::uint32_t group) const
{
    std::scoped_lock lock(mutex_);
    return attached(group).array->rebuild_status();
}

bool storage_pool::zone_writable(const std::string& name, std::uint32_t zone) const
{
    std::scoped_lock lock(mutex_);
    const auto& v = volume(name);
    require(zone < v.extents.size(), errc::bounds, "pool zone exceeds volume");
    const auto& a = attached_[v.extents[zone].group].array;
    return !poisoned_ && catalog_->writable() && a && a->writable()
           && (!state_.move || state_.move->volume != name || state_.move->zone != zone);
}

void storage_pool::begin_group_replacement(
    std::uint64_t sequence,
    std::uint32_t group,
    const std::map<std::uint32_t, std::string>& expected,
    const std::map<std::uint32_t, stripe_replacement>& replacements
)
{
    auto transaction = lock_block_transaction();
    std::scoped_lock lock(mutex_);
    can_modify();
    require(sequence == state_.sequence, errc::resource, "pool catalog sequence changed");
    require(!state_.move, errc::resource, "finish or cancel migration before member replacement");
    require(!state_.balance, errc::resource, "finish or cancel balance before member replacement");
    auto& array = attached(group).array;
    require(
        !array->rebuild_status() && array->writable(),
        errc::resource,
        "group needs recovery or already has a rebuild"
    );
    auto members = array->group_info();
    require(
        !replacements.empty() && replacements.size() == expected.size(),
        errc::invalid,
        "replacement slots and expected members differ"
    );
    std::set<std::string> identities;
    for (const auto& a : attached_)
    {
        if (a.array)
        {
            for (const auto& id : a.array->group_info().members)
            {
                identities.insert(id);
            }
        }
    }
    for (const auto& [slot, candidate] : replacements)
    {
        require(
            slot < members.config.members && expected.contains(slot) && expected.at(slot) == members.members.at(slot),
            errc::resource,
            "replacement no longer names the current member"
        );
        require(
            candidate.metadata && candidate.data && candidate.metadata->identity() == candidate.data->identity()
                && identities.insert(candidate.metadata->identity()).second,
            errc::invalid,
            "replacement identity is already attached or duplicated"
        );
    }
    // The native enrollment carries its own durable epoch and target roster.
    // Catalog sequence need not change: expected old member identities reject
    // replay after completion, while an active job rejects duplicate starts.
    array->begin_replacement(replacements);
}

bool storage_pool::step_group_rebuild(std::uint32_t group, std::size_t max_bytes)
{
    auto transaction = lock_block_transaction();
    std::scoped_lock lock(mutex_);
    require(!poisoned_, errc::read_only, "pool needs recovery");
    return attached(group).array->step_rebuild(max_bytes);
}

void storage_pool::pause_group_rebuild(std::uint32_t group, std::uint64_t epoch, bool paused)
{
    auto transaction = lock_block_transaction();
    std::scoped_lock lock(mutex_);
    require(!poisoned_, errc::read_only, "pool needs recovery");
    auto& array = attached(group).array;
    const auto job = require_value(array->rebuild_status(), errc::resource, "replacement epoch changed or completed");
    require(job.epoch == epoch, errc::resource, "replacement epoch changed or completed");
    if (job.paused != paused)
    {
        array->pause_rebuild(paused);
    }
}
} // namespace tau::shora
