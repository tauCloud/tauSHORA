#pragma once
// Live pool administration commands served on the control socket.
#include "ublk_export.hpp"

namespace tau::shora::lab
{
inline std::uint64_t control_number(const std::string& text)
{
    std::uint64_t value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    tau::shora::require(
        error == std::errc{} && end == text.data() + text.size(),
        tau::shora::errc::invalid,
        "invalid unsigned control argument"
    );
    return value;
}

inline std::uint32_t control_small(const std::string& text)
{
    auto value = control_number(text);
    tau::shora::require(value <= UINT32_MAX, tau::shora::errc::bounds, "control argument exceeds 32 bits");
    return static_cast<std::uint32_t>(value);
}

inline std::uint32_t control_group(const tau::shora::storage_pool& pool, const std::string& id)
{
    auto groups = pool.groups();
    for (std::uint32_t i = 0; i < groups.size(); ++i)
    {
        if (groups[i].id == id)
        {
            return i;
        }
    }
    throw tau::shora::error(tau::shora::errc::invalid, "unknown pool group identity");
}

inline std::string pool_group_status(const tau::shora::storage_pool& pool, std::uint32_t group)
{
    using namespace tau::shora;
    auto info = pool.group_members(group);
    auto job = pool.group_rebuild_status(group);
    std::string out = "{\"group\":" + json_quote(pool.groups().at(group).id)
                      + ",\"sequence\":" + std::to_string(pool.sequence())
                      + ",\"writable\":" + (pool.group_writable(group) ? "true" : "false") + ",\"members\":[";
    for (std::uint32_t i = 0; i < info.config.members; ++i)
    {
        if (i)
        {
            out += ',';
        }
        out += "{\"slot\":" + std::to_string(i) + ",\"member\":" + json_quote(info.members.at(i)) + "}";
    }
    out += "],\"rebuild\":";
    if (!job)
    {
        return out + "null}";
    }
    out += "{\"epoch\":" + std::to_string(job->epoch) + ",\"paused\":" + (job->paused ? "true" : "false")
           + ",\"zone\":" + std::to_string(job->zone) + ",\"copied_bytes\":" + std::to_string(job->copied_bytes)
           + ",\"completed_zones\":" + std::to_string(std::count(job->done.begin(), job->done.end(), 1))
           + ",\"total_zones\":" + std::to_string(job->done.size()) + ",\"targets\":[";
    bool first = true;
    for (const auto& [slot, id] : job->targets)
    {
        if (!first)
        {
            out += ',';
        }
        first = false;
        out += "{\"slot\":" + std::to_string(slot) + ",\"member\":" + json_quote(id) + "}";
    }
    return out + "]}}";
}

inline std::string pool_control_status(
    const pool_session& session,
    const std::vector<std::unique_ptr<ublk_export>>& exports
)
{
    using namespace tau::shora;
    auto pool = session.pool;
    auto groups = pool->groups();
    auto volumes = pool->volumes();
    std::string out = "{\"pool\":" + json_quote(pool->id()) + ",\"sequence\":" + std::to_string(pool->sequence())
                      + ",\"read_only\":" + (session.read_only ? "true" : "false")
                      + ",\"failed\":" + (session.failed ? "true" : "false") + ",\"groups\":[";
    for (std::size_t i = 0; i < groups.size(); ++i)
    {
        if (i)
        {
            out += ',';
        }
        const auto& g = groups[i];
        out += "{\"id\":" + json_quote(g.id) + ",\"zones\":" + std::to_string(g.zones)
               + ",\"zone_sectors\":" + std::to_string(g.zone_blocks * (g.block_size / 512)) + ",\"writable\":"
               + (pool->group_writable(static_cast<std::uint32_t>(i)) ? "true" : "false") + ",\"rebuilding\":"
               + (pool->group_rebuild_status(static_cast<std::uint32_t>(i)) ? "true" : "false") + "}";
    }
    out += "],\"volumes\":[";
    bool first = true;
    for (const auto& [name, v] : volumes)
    {
        if (!first)
        {
            out += ',';
        }
        first = false;
        out += "{\"name\":" + json_quote(name) + ",\"uuid\":" + json_quote(v.uuid)
               + ",\"zones\":" + std::to_string(v.extents.size()) + "}";
    }
    out += "],\"move\":";
    if (auto job = pool->move_status())
    {
        out += "{\"volume\":" + json_quote(job->volume) + ",\"zone\":" + std::to_string(job->zone)
               + ",\"target\":" + json_quote(groups.at(job->destination.group).id)
               + ",\"paused\":" + (job->paused ? "true" : "false") + "}";
    }
    else
    {
        out += "null";
    }
    out += ",\"directory_version\":" + std::to_string(pool->directory_version())
           + ",\"balance\":" + lab::balance_job_json(pool->balance_status());
    out += ",\"exports\":[";
    first = true;
    for (const auto& device : exports)
    {
        if (!first)
        {
            out += ',';
        }
        first = false;
        out += "{\"id\":" + std::to_string(device->id())
               + ",\"sectors\":" + std::to_string(device->backend().parameters().basic.dev_sectors);
        if (auto* view = dynamic_cast<pool_backend*>(&device->backend()))
        {
            out += ",\"volume_uuid\":" + json_quote(volumes.at(view->volume()).uuid) + ",\"first_zone\":"
                   + std::to_string(view->first_zone()) + ",\"zones\":" + std::to_string(view->zone_count());
        }
        out += "}";
    }
    return out + "]}";
}

inline std::string pool_control_command(
    const std::vector<std::string>& args,
    pool_session& session,
    const std::shared_ptr<pool_session>& shared_session,
    std::vector<std::unique_ptr<ublk_export>>& exports,
    io_ring& ring,
    int fd,
    __u64 features
)
{
    using namespace tau::shora;
    require(!args.empty(), errc::invalid, "control command is missing");
    auto pool = session.pool;
    if (args[0] == "status")
    {
        require(args.size() == 1, errc::invalid, "status takes no arguments");
        return pool_control_status(session, exports);
    }
    if (args[0] == "group-status")
    {
        require(args.size() == 2, errc::invalid, "group-status requires GROUP");
        return pool_group_status(*pool, control_group(*pool, args[1]));
    }
    if (args[0] == "balance-plan" || args[0] == "balance-status")
    {
        require(args.size() == 1, errc::invalid, "balance inspection takes no arguments");
        return args[0] == "balance-plan" ? lab::balance_plan_json(*pool) : lab::balance_status_json(*pool);
    }
    if (args[0] == "extents")
    {
        require(args.size() == 4, errc::invalid, "extents requires VOLUME OFFSET COUNT");
        auto all = pool->volumes();
        auto found = all.find(args[1]);
        require(found != all.end(), errc::invalid, "unknown volume");
        auto first = control_small(args[2]);
        auto count = control_small(args[3]);
        const auto& extents = found->second.extents;
        require(count && count <= 64 && first < extents.size(), errc::bounds, "invalid extent page");
        std::string out = "{\"sequence\":" + std::to_string(pool->sequence()) + ",\"extents\":[";
        for (std::size_t i = first; i < std::min(extents.size(), static_cast<std::size_t>(first) + count); ++i)
        {
            if (i != first)
            {
                out += ',';
            }
            out += "{\"index\":" + std::to_string(i) + ",\"group\":" + std::to_string(extents[i].group)
                   + ",\"zone\":" + std::to_string(extents[i].zone) + "}";
        }
        return out + "]}";
    }
    require(
        !session.read_only && !session.failed,
        errc::read_only,
        "control mutations require a writable pool session"
    );
    require(args.size() >= 2, errc::invalid, "mutation requires the expected catalog sequence");
    // Catalog administration and background migration run on this one main
    // thread. I/O workers never change the pool directory sequence.
    require(
        control_number(args[1]) == pool->sequence(),
        errc::resource,
        "catalog sequence changed; inspect status before retrying"
    );
    if (args[0] == "balance-start")
    {
        require(
            args.size() == 3 && (args[2] == "paused" || args[2] == "running"),
            errc::invalid,
            "balance-start requires SEQUENCE paused|running"
        );
        std::scoped_lock lock(session.administration);
        pool->begin_balance(control_number(args[1]), session.owning_leases(), args[2] == "paused");
        return lab::balance_status_json(*pool);
    }
    if (args[0] == "balance-pause" || args[0] == "balance-resume" || args[0] == "balance-cancel")
    {
        require(args.size() == 3, errc::invalid, "balance control requires SEQUENCE EPOCH");
        std::scoped_lock lock(session.administration);
        if (args[0] == "balance-cancel")
        {
            pool->cancel_balance(control_number(args[2]));
        }
        else
        {
            pool->pause_balance(control_number(args[2]), args[0] == "balance-pause");
        }
        return lab::balance_status_json(*pool);
    }
    if (args[0] == "member-replace")
    {
        require(
            args.size() >= 6 && (args.size() - 3) % 3 == 0 && (args.size() - 3) / 3 <= 2,
            errc::invalid,
            "member-replace requires SEQUENCE GROUP SLOT OLD_MEMBER PATH [SLOT OLD_MEMBER PATH]"
        );
        auto group = control_group(*pool, args[2]);
        std::map<std::uint32_t, std::string> expected;
        std::map<std::uint32_t, stripe_replacement> candidates;
        for (std::size_t at = 3; at < args.size(); at += 3)
        {
            auto slot = control_small(args[at]);
            require(expected.emplace(slot, args[at + 1]).second, errc::invalid, "duplicate replacement slot");
            auto members = open_zoned_members(std::vector<std::string>{args[at + 2]}, true);
            candidates.emplace(slot, stripe_replacement{members.metadata.front(), members.data.front()});
        }
        std::scoped_lock administration(session.administration);
        pool->begin_group_replacement(control_number(args[1]), group, expected, candidates);
        return pool_group_status(*pool, group);
    }
    if (args[0] == "member-pause" || args[0] == "member-resume")
    {
        require(args.size() == 4, errc::invalid, "member pause/resume requires SEQUENCE GROUP EPOCH");
        auto group = control_group(*pool, args[2]);
        std::scoped_lock administration(session.administration);
        pool->pause_group_rebuild(group, control_number(args[3]), args[0] == "member-pause");
        return pool_group_status(*pool, group);
    }
    if (args[0] == "group-add")
    {
        require(args.size() >= 4, errc::invalid, "group-add requires SEQUENCE MEMBER...");
        std::vector<std::string> paths(args.begin() + 2, args.end());
        auto candidate = open_native(paths);
        session.check_group(candidate, session.block_only && session.zoned_leases.empty());
        session.sessions.reserve(session.sessions.size() + 1);
        pool->add_group(candidate.array);
        session.sessions.push_back(std::move(candidate));
    }
    else if (args[0] == "volume-create")
    {
        require(
            args.size() == 4 || args.size() == 5,
            errc::invalid,
            "volume-create requires SEQUENCE NAME ZONES [GROUP]"
        );
        pool->create_volume(args[2], control_small(args[3]), args.size() == 5 ? args[4] : "");
    }
    else if (args[0] == "volume-grow")
    {
        require(
            args.size() == 4,
            errc::invalid,
            "volume-grow requires SEQUENCE NAME ZONES; exported volumes need grow-export"
        );
        pool->grow_volume(args[2], control_small(args[3]));
    }
    else if (args[0] == "move-start")
    {
        require(
            args.size() == 6 && (args[5] == "paused" || args[5] == "running"),
            errc::invalid,
            "move-start requires SEQUENCE VOLUME ZONE TARGET paused|running"
        );
        std::shared_ptr<void> lease;
        if (auto it = session.zoned_leases.find(args[2]); it != session.zoned_leases.end())
        {
            lease = it->second.lock();
        }
        std::scoped_lock administration(session.administration);
        pool->begin_move(args[2], control_small(args[3]), args[4], lease, args[5] == "paused");
    }
    else if (args[0] == "move-pause" || args[0] == "move-resume" || args[0] == "move-cancel")
    {
        require(args.size() == 2, errc::invalid, "move control requires only SEQUENCE");
        if (args[0] == "move-cancel")
        {
            pool->cancel_move();
        }
        else
        {
            pool->pause_move(args[0] == "move-pause");
        }
    }
    else if (args[0] == "range-export" || args[0] == "grow-export")
    {
        for (const auto& group : session.sessions)
        {
            session.check_group(group, false);
        }
        const bool grow = args[0] == "grow-export";
        require(
            args.size() == (grow ? 5U : 6U),
            errc::invalid,
            "grow-export requires SEQUENCE VOLUME ZONES ID; range-export requires SEQUENCE VOLUME FIRST ZONES ID"
        );
        auto id = control_small(args.back());
        require(id >= 20 && id <= 31 && exports.size() < 12, errc::bounds, "live export ID must be 20..31");
        require(features & UBLK_F_ZONED, errc::unsupported, "kernel lacks zoned ublk support");
        for (const auto& device : exports)
        {
            require(device->id() != id, errc::resource, "export ID is already owned");
        }
        ublksrv_ctrl_dev_info existing{};
        auto present = admin(ring, fd, UBLK_U_CMD_GET_DEV_INFO, id, &existing, sizeof(existing));
        bool reusable = present == 0 && confirmed_dead(existing) && existing.ublksrv_flags == native_server_marker;
        require(
            present == -ENODEV || present == -ENOENT || reusable,
            errc::resource,
            "export ID is present or cannot be checked"
        );
        auto zones = pool->report_volume(args[2]);
        auto first = grow ? static_cast<std::uint32_t>(zones.size()) : control_small(args[3]);
        auto count = control_small(args[grow ? 3 : 4]);
        require(count && count <= 1024, errc::bounds, "invalid live range size");
        if (!grow)
        {
            require(first < zones.size() && count <= zones.size() - first, errc::bounds, "export range exceeds volume");
        }
        std::shared_ptr<void> lease;
        for (const auto& device : exports)
        {
            if (auto* view = dynamic_cast<pool_backend*>(&device->backend()); view && view->volume() == args[2])
            {
                require(
                    static_cast<std::uint64_t>(first) + count <= view->first_zone()
                        || static_cast<std::uint64_t>(view->first_zone()) + view->zone_count() <= first,
                    errc::resource,
                    "zoned export ranges must not overlap"
                );
                lease = session.zoned_leases.at(args[2]).lock();
            }
        }
        exports.reserve(exports.size() + 1);
        if (grow)
        {
            require(
                static_cast<bool>(lease),
                errc::invalid,
                "grow-export requires an existing zoned view of the volume"
            );
            pool->grow_volume(args[2], count, lease);
        }
        // Durable growth precedes registration. Failure here retains the new
        // HDD extents; range-export can expose them after status reconciliation.
        auto backend = std::make_unique<pool_backend>(args[2], shared_session, first, count);
        auto device = std::make_unique<ublk_export>(ring, fd, id, true, std::move(backend));
        device->start(features, false);
        device->announce();
        exports.push_back(std::move(device));
    }
    else
    {
        throw error(errc::unsupported, "unknown pool control command");
    }
    return pool_control_status(session, exports);
}
} // namespace tau::shora::lab
