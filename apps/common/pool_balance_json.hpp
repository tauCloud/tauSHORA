#pragma once
#include <tau/shora/pool/pool.hpp>

namespace tau::shora::lab
{
inline std::string balance_job_json(const std::optional<pool_balance>& job, bool scope = false)
{
    if (!job)
    {
        return "null";
    }
    auto out = "{\"epoch\":" + std::to_string(job->epoch) + ",\"completed\":" + std::to_string(job->completed)
               + ",\"paused\":" + (job->paused ? "true" : "false")
               + ",\"scope_count\":" + std::to_string(job->volumes.size());
    if (scope)
    {
        out += ",\"volumes\":[";
        bool first = true;
        for (const auto& name : job->volumes)
        {
            if (!first)
            {
                out += ',';
            }
            first = false;
            out += json_quote(name);
        }
        out += ']';
    }
    return out + '}';
}

inline std::string balance_status_json(const storage_pool& pool)
{
    return "{\"sequence\":" + std::to_string(pool.sequence())
           + ",\"directory_version\":" + std::to_string(pool.directory_version())
           + ",\"balance\":" + balance_job_json(pool.balance_status(), true) + '}';
}

inline std::string balance_plan_json(const storage_pool& pool)
{
    auto plan = pool.balance_plan();
    auto groups = pool.groups();
    auto out = "{\"sequence\":" + std::to_string(plan ? plan->sequence : pool.sequence())
               + ",\"policy\":\"assigned-zone-capacity\",\"plan\":";
    if (!plan)
    {
        return out + "null}";
    }
    return out + "{\"volume\":" + json_quote(plan->volume) + ",\"zone\":" + std::to_string(plan->zone) + ",\"source\":"
           + json_quote(groups.at(plan->source).id) + ",\"target\":" + json_quote(groups.at(plan->target).id)
           + ",\"copy_bytes\":" + std::to_string(checked_mul(plan->blocks, groups.at(plan->source).block_size)) + "}}";
}
} // namespace tau::shora::lab
