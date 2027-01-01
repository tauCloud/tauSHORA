#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

namespace tau::shora
{
bool stripe_array::fold_logged_index(
    const std::string& id,
    const std::shared_ptr<void>& lease,
    std::shared_ptr<paged_index::dense_fold>& job,
    std::uint32_t pairs,
    const std::function<paged_index::index_pair(std::uint32_t)>& read,
    const byte_buffer& context,
    bool sliced
)
{
    const exclusive_section section(*this);
    require_mutable();
    auto& item = indexes_.at(id);
    require(
        checkpoint_only_ && !store_.log_fence().empty() && !item.dirty && !item.owner.empty() && item.tree->writable(),
        errc::invalid,
        "index fold needs an idle bound writer"
    );
    authorize_zone(volumes_.at(item.owner).front(), lease);
    const root_reservation reserve(*this, id, context.size());
    try
    {
        if (!item.tree->replace_dense(job, pairs, read, context, sliced))
        {
            return false;
        }
        item.committed_context = item.tree->context();
        item.live_root_bytes = item.root.size();
        return true;
    }
    catch (...)
    {
        poison();
        throw;
    }
}
} // namespace tau::shora
