#include "admin.hpp"

#include <tau/shora/device/linux_zoned.hpp>
#include "../common/fs_growth.hpp"
#include "../common/fs_roster.hpp"
#include "../common/scrub_json.hpp"
#include "member_stats.hpp"
#include "request_stats.hpp"

#include <ctime>
#include <filesystem>

namespace tau::shora::cli
{
namespace
{
std::uint64_t boot_ns()
{
    timespec now{};
    require(clock_gettime(CLOCK_BOOTTIME, &now) == 0, errc::io, "cannot read suspend-aware clock");
    return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

std::uint32_t member_slot(const std::string& text)
{
    std::uint32_t slot = 0;
    const auto* const end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, slot);
    require(ec == std::errc{} && ptr == end, errc::invalid, "expected a zero-based member slot");
    return slot;
}
} // namespace

fs_admin::fs_admin(
    shora_fs& fs,
    fs_maintenance& maintenance,
    stripe_array& array,
    std::string volume,
    bool physical,
    const std::string& socket,
    const char* directory,
    request_stats* requests,
    const member_stats* members,
    unsigned uring_depth
)
    : fs_(fs)
    , jobs_(fs)
    , maintenance_(maintenance)
    , array_(array)
    , volume_(std::move(volume))
    , physical_(physical)
    , requests_(requests)
    , members_(members)
    , uring_depth_(uring_depth)
{
    if (!socket.empty())
    {
        namespace path = std::filesystem;
        const auto parent = path::canonical(path::path(socket).parent_path());
        const auto relative = parent.lexically_relative(path::canonical(directory));
        require(!relative.empty() && *relative.begin() == "..", errc::invalid, "keep admin socket outside mount");
        server_ = std::make_unique<control_server>(socket, [this](const auto& args) { return command(args); });
        if (requests_)
        {
            requests_->enable_observation();
        }
    }
    if (fs_.writable())
    {
        const auto guard = maintenance_.acquire();
        const auto job = jobs_.status();
        sampling_ = fs_.format_version() == 4;
        active_ = job.type != fs_job_status::kind::idle && !job.paused;
    }
}

stripe_replacement fs_admin::open_target(const std::string& path) const
{
    namespace files = std::filesystem;
    require(files::path(path).is_absolute(), errc::invalid, "replacement requires an absolute path");
    if (physical_)
    {
        require(files::is_block_file(path), errc::invalid, "expected a labelled HM-SMR device");
        auto member = linux_zoned_device::open(path, true);
        return {member->metadata(), std::move(member)};
    }
    require(files::is_regular_file(path), errc::invalid, "expected a zoned emulator file");
    const std::array<std::string, 1> paths{path};
    auto member = open_zoned_files(paths, true, true);
    return {member.metadata.front(), member.data.front()};
}

std::string fs_admin::status()
{
    const auto job = jobs_.status();
    const auto staging = fs_.staging_stats();
    const auto stats = fs_.stats();
    using kind = fs_job_status::kind;
    const auto* const name = job.type == kind::idle ? "idle" : job.type == kind::scrub ? "scrub" : "rebuild";
    const auto zones = array_.report_volume(volume_);
    const auto roster = array_.group_info();
    const auto index = array_.index_stats("fs/" + volume_);
    std::ostringstream out;
    out << std::boolalpha << R"({"volume":)" << json_quote(volume_) << R"(,"fs_format":)" << fs_.format_version()
        << R"(,"read_repair":)" << read_repair_json(array_.read_stats(), roster.config.members) << R"(,"roster":)"
        << roster_json(roster) << R"(,"job":)" << json_quote(name) << R"(,"paused":)" << job.paused
        << R"(,"repair_kib_per_second":)" << job.repair_kib_per_second << R"(,"enrolling":)" << job.enrolling
        << R"(,"writable":)" << job.writable << R"(,"failed":)" << job.failed << R"(,"zone":)" << job.zone
        << R"(,"zones":)" << job.zones << R"(,"copied_bytes":)" << job.copied_bytes << R"(,"volume_zones":)"
        << zones.size() << R"(,"capacity_bytes":)"
        << checked_mul(zones.size(), checked_mul(zones.front().capacity, array_.block_size()))
        << R"(,"metadata_pages":)" << index.total_pages << R"(,"dirty":)" << staging.dirty << R"(,"drained":)"
        << staging.drained << R"(,"live_bytes":)" << stats.live << R"(,"used_bytes":)" << stats.used
        << R"(,"kept_history_bytes":)" << stats.kept_history << R"(,"reclaimable_history_bytes":)"
        << stats.reclaimable_history << R"(,"syncs":)" << stats.syncs << R"(,"resets":)" << stats.resets << '}';
    return out.str();
}

std::string fs_admin::command(const std::vector<std::string>& args)
{
    require(args.size() >= 2 && args[0] == "fs", errc::invalid, "expected a filesystem command");
    const auto& op = args[1];
    if (op == "stripe-reads")
    {
        require(args.size() == 2, errc::invalid, "expected stripe-reads without arguments");
        // The lifetime counters and cache gauge are sampled independently.
        // This path takes only the cache and repair queue leaf locks.
        const auto begin = monotonic_ns();
        const auto r = array_.read_stats();
        const auto end = monotonic_ns();
        std::ostringstream out;
        out << R"({"begin_ns":)" << begin << R"(,"end_ns":)" << end << R"(,"member_reads":)" << r.member_reads
            << R"(,"cache_hits":)" << r.cache_hits << R"(,"prefetched":)" << r.prefetched << R"(,"prefetch_dropped":)"
            << r.prefetch_dropped << R"(,"degraded":)" << r.degraded << R"(,"retries":)" << r.retries
            << R"(,"cached_bytes":)" << r.cached_bytes << '}';
        return out.str();
    }
    if (op == "member-io")
    {
        require(args.size() == 2, errc::invalid, "expected member-io without arguments");
        require(members_ != nullptr, errc::unsupported, "mount with --member-stats to observe device I/O");
        return members_->json();
    }
    if (op == "requests")
    {
        const bool begin = args.size() == 3 && args[2] == "begin";
        require(args.size() == 2 || begin, errc::invalid, "expected requests [begin]");
        require(requests_ != nullptr, errc::unsupported, "mount with --request-stats to observe requests");
        auto report = requests_->snapshot(begin, uring_depth_);
        if (!report)
        {
            throw error(errc::resource, "cannot start a window while callbacks are active");
        }
        return std::move(*report);
    }
    const bool replace = op == "replace";
    const bool repair = op == "scrub-repair";
    const bool clear = op == "clear-failing";
    const auto count = replace ? 4U : repair || clear ? 3U : 2U;
    require(op == "grow" || args.size() == count, errc::invalid, "invalid argument count");
    require(op == "status" || op == "scrub-report" || fs_.writable(), errc::read_only, "read-only filesystem");

    // Resolve and open the candidate outside the guard. Its path may
    // traverse a FUSE mount. The array checks membership under the guard.
    std::map<std::uint32_t, stripe_replacement> targets;
    if (replace)
    {
        const auto slot = member_slot(args[2]);
        targets.emplace(slot, open_target(args[3]));
    }
    const auto guard = maintenance_.acquire();
    if (op == "status")
    {
        return status();
    }
    if (op == "scrub-report")
    {
        const auto report = array_.maintenance_report();
        const auto owners = fs_.affected_files(report);
        return scrub_json(report, &owners);
    }
    if (op == "grow")
    {
        const growth_request request{std::span(args).subspan(2)};
        return request.json(
            request.apply ? fs_.grow(request.zones, request.pages) : fs_.plan_growth(request.zones, request.pages)
        );
    }
    if (replace)
    {
        jobs_.begin_replacement(targets);
        active_ = true;
    }
    else if (op == "scrub" || repair)
    {
        std::uint32_t rate = 0;
        if (repair)
        {
            const auto* end = args[2].data() + args[2].size();
            const auto [ptr, ec] = std::from_chars(args[2].data(), end, rate);
            require(ec == std::errc{} && ptr == end && rate, errc::invalid, "expected a positive KiB/s rate");
        }
        jobs_.begin_scrub(rate);
        active_ = true;
    }
    else if (clear)
    {
        array_.clear_failing(member_slot(args[2]));
    }
    else if (op == "cancel")
    {
        jobs_.cancel_scrub();
        active_ = false;
    }
    else if (op == "pause" || op == "resume")
    {
        jobs_.pause(op == "pause");
        active_ = op == "resume";
    }
    else if (op == "sync")
    {
        fs_.sync();
    }
    else
    {
        throw error(errc::invalid, "unknown mounted filesystem command");
    }
    return status();
}

void fs_admin::stop_sampling() noexcept
{
    sampling_ = false;
}

shora_fs::history_point fs_admin::sample()
{
    require(sampling_, errc::read_only, "history sampling is disabled");
    const auto now = boot_ns();
    auto point = fs_.sample(shora_fs::unix_ns());
    last_sample_ = now;
    return point;
}

void fs_admin::tick()
{
    const auto guard = maintenance_.acquire();
    // DESTROY may have arrived while waiting for the foreground.
    if (!sampling_ || !jobs_.status().writable)
    {
        return;
    }
    const auto now = boot_ns();
    try
    {
        if (fs_.sample_if_due(shora_fs::unix_ns(), now - last_sample_))
        {
            last_sample_ = now;
        }
    }
    catch (const error& e)
    {
        // A full index can refuse the point. Never hide a failed barrier.
        fs_.require_live();
        if (e.code != errc::no_space)
        {
            throw;
        }
    }
}

void fs_admin::run(std::stop_token stop)
{
    using namespace std::chrono_literals;
    try
    {
        using clock = std::chrono::steady_clock;
        std::condition_variable_any wake;
        std::mutex mutex;
        std::unique_lock sleep(mutex);
        auto next = clock::now();
        while (!stop.stop_requested())
        {
            if (server_)
            {
                server_->poll();
            }
            if (active_ && array_.maintenance_delay().count() == 0)
            {
                const auto guard = maintenance_.acquire();
                try
                {
                    active_ = !jobs_.step();
                }
                catch (...)
                {
                    // Keep status available. The job layer blocks writes
                    // and wakes waiters until the next assembly.
                    active_ = false;
                    failure_ = std::current_exception();
                }
            }
            if (sampling_ && clock::now() >= next)
            {
                tick();
                next = clock::now() + 250ms;
            }
            if (!server_ && !active_ && !sampling_)
            {
                return;
            }
            wake.wait_for(sleep, stop, active_ ? 1ms : server_ ? 10ms : 250ms, [] { return false; });
        }
    }
    catch (...)
    {
        failure_ = std::current_exception();
    }
}

void fs_admin::start()
{
    if (sampling_)
    {
        last_sample_ = boot_ns();
    }
    if (active_ || server_ || sampling_)
    {
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }
}

void fs_admin::finish()
{
    if (worker_.joinable())
    {
        worker_.request_stop();
        worker_.join();
    }
    if (failure_)
    {
        std::rethrow_exception(failure_);
    }
    if (fs_.writable())
    {
        const auto guard = maintenance_.acquire();
        jobs_.stop_waiters();
        // The FUSE loop has drained. Complete just the metadata handoff
        // needed for the final barrier. A paused copy stays paused.
        while (jobs_.status().enrolling)
        {
            jobs_.step();
        }
    }
}
} // namespace tau::shora::cli
