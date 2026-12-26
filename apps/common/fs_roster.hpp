#pragma once
#include <tau/shora/array/stripe_array.hpp>

namespace tau::shora::cli
{
// group_info appends proposed newcomers while enrollment is in progress.
// Only the committed prefix identifies the zero-based replacement slots.
inline std::string roster_json(const stripe_group_info& group)
{
    std::string result = "[";
    for (std::uint32_t slot = 0; slot < group.config.members; ++slot)
    {
        if (slot)
        {
            result += ',';
        }
        result += json_quote(group.members.at(slot));
    }
    return result + ']';
}
} // namespace tau::shora::cli
