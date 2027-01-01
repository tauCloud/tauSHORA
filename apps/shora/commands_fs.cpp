#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/fs/write_log_fence.hpp>
#include "../common/fs_growth.hpp"
#include "../common/fs_roster.hpp"
#include "../common/scrub_json.hpp"
#include "commands.hpp"

#include <chrono>

namespace tau::shora::cli
{
namespace
{
// Opening member files for mutation can itself publish native recovery.
// Inspect on a read-only assembly first, then check that the exclusive
// assembly identifies the same incarnation and checkpoint before replay.
struct offline_set
{
    std::vector<std::string> paths;
    std::string incarnation;
    std::uint64_t sequence = 0;
    bool require_clean_history;

    explicit offline_set(const invocation& in, int first, bool strict = false)
        : require_clean_history(strict)
    {
        for (int i = first; i < in.argc; ++i)
        {
            require(!std::string_view(in.argv[i]).starts_with("--"), errc::invalid, "unknown filesystem option");
            paths.emplace_back(in.argv[i]);
        }
        require(!paths.empty(), errc::invalid, "expected at least one native member");
    }

    stripe_array open(bool writable = false)
    {
        auto devices = open_zoned_members(paths, writable);
        auto store = checkpoint_store::assemble(devices.metadata, writable);
        if (writable)
        {
            require(
                store.incarnation() == incarnation && store.sequence() == sequence && store.healthy()
                    && !store.maintenance() && store.members().size() == paths.size(),
                errc::resource,
                "array changed or incomplete since read-only inspection"
            );
        }
        else
        {
            require(incarnation.empty() || incarnation == store.incarnation(), errc::resource, "array has changed");
            incarnation = store.incarnation();
            sequence = store.sequence();
        }
        // Run the same history checks in preflight, after obtaining the
        // writer leases and on the independent post-publication read.
        array_options options;
        options.require_clean_history = writable || require_clean_history;
        return {std::move(store), std::move(devices.data), options};
    }
};

void require_idle(const stripe_array& array)
{
    require(
        array.redundancy_restored() && !array.maintenance_status() && !array.rebuild_status(),
        errc::resource,
        "offline changes require all replicas and no active jobs"
    );
}

void status(offline_set& members, const std::string& id)
{
    auto array = members.open();
    const shora_fs fs(array, id, shora_fs::mode::check);
    const auto space = fs.stats();
    const auto index = array.index_stats("fs/" + id);
    const auto group = array.group_info();
    std::cout << std::boolalpha << R"({"volume":)" << json_quote(id) << R"(,"layout":)"
              << json_quote(group.config.name()) << R"(,"array_format":)" << array.format_version()
              << R"(,"fs_format":)" << fs.format_version() << R"(,"members":)" << group.config.members
              << R"(,"roster":)" << roster_json(group) << R"(,"supplied":)" << members.paths.size()
              << R"(,"redundancy_restored":)" << array.redundancy_restored() << R"(,"rebuilding":)"
              << array.rebuild_status().has_value() << R"(,"maintenance":)" << array.maintenance_status().has_value()
              << R"(,"zones":)" << array.report_volume(id).size() << R"(,"capacity_bytes":)" << space.capacity
              << R"(,"live_bytes":)" << space.live << R"(,"used_bytes":)" << space.used << R"(,"kept_history_bytes":)"
              << space.kept_history << R"(,"reclaimable_history_bytes":)" << space.reclaimable_history
              << R"(,"written_bytes":)" << space.written << R"(,"reserve_bytes":)" << space.reserve << R"(,"inodes":)"
              << fs.entry_count() << R"(,"metadata_pages":)" << index.total_pages << R"(,"used_pages":)"
              << index.used_pages << "}\n";
}

void list_entry(const shora_fs::file& file)
{
    // Names can contain arbitrary bytes, including non-UTF-8 sequences.
    constexpr auto digits = "0123456789abcdef";
    std::string hex;
    hex.reserve(file.name.size() * 2);
    for (unsigned char ch : file.name)
    {
        hex += digits[ch >> 4];
        hex += digits[ch & 15];
    }
    const auto& a = file.attrs;
    std::cout << std::boolalpha << R"({"ino":)" << file.ino << R"(,"parent":)" << file.parent << R"(,"name_hex":")"
              << hex << R"(","directory":)" << file.directory << R"(,"size":)" << file.size << R"(,"allocated":)"
              << file.allocated << R"(,"uid":)" << a.uid << R"(,"gid":)" << a.gid << R"(,"mode":)" << a.mode
              << R"(,"atime_ns":)" << a.atime_ns << R"(,"mtime_ns":)" << a.mtime_ns << R"(,"ctime_ns":)" << a.ctime_ns
              << "}\n";
    require(static_cast<bool>(std::cout), errc::io, "filesystem listing output failed");
}

void bounded_output(const invocation& in, const std::string& id, bool list)
{
    require(list || in.argc >= 8, errc::invalid, "expected inode, byte offset, length and members");
    const auto ino = list ? 0 : number(in.argv[4]);
    auto offset = list ? 0 : number(in.argv[5]);
    auto remaining = list ? 0 : number(in.argv[6]);
    offline_set members(in, list ? 4 : 7);
    auto array = members.open();
    const shora_fs::bounded_reader fs(array, id);
    if (list)
    {
        list_entry(require_value(fs.stat(shora_fs::root), errc::corrupt, "missing root directory"));
        fs.visit(list_entry);
    }
    else
    {
        const auto entry = require_value(fs.stat(ino), errc::invalid, "unknown inode");
        require(!entry.directory, errc::invalid, "expected a regular file");
        require(offset <= entry.size && remaining <= entry.size - offset, errc::bounds, "range exceeds file size");
        while (remaining)
        {
            const auto count = std::min<std::uint64_t>(1_MiB, remaining);
            const auto bytes = fs.read(ino, offset, static_cast<std::size_t>(count));
            require(bytes.size() == count, errc::io, "short filesystem read");
            std::cout.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            require(static_cast<bool>(std::cout), errc::io, "filesystem read output failed");
            offset += count;
            remaining -= count;
        }
    }
    std::cout.flush();
    require(static_cast<bool>(std::cout), errc::io, "filesystem output flush failed");
}

void check(offline_set& members, const std::string& id, bool repair)
{
    shora_fs::fsck_report report;
    {
        auto array = members.open();
        scrub_diagnostics(std::cerr, array, id);
        report = shora_fs::fsck(array, id);
        if (repair && report.complete && report.planned)
        {
            require_idle(array);
        }
    }
    if (repair && report.complete && report.planned)
    {
        {
            auto array = members.open(true);
            require_idle(array);
            report = shora_fs::fsck(array, id, true);
        }
        if (report.clean())
        {
            auto reopened = members.open();
            const auto verify = shora_fs::fsck(reopened, id);
            require(
                verify.clean() && verify.transaction == report.transaction,
                errc::corrupt,
                "repair did not persist"
            );
        }
    }
    std::cout << std::boolalpha << R"({"volume":)" << json_quote(id) << R"(,"complete":)" << report.complete
              << R"(,"clean":)" << report.clean() << R"(,"fs_format":)" << report.format_version << R"(,"transaction":)"
              << report.transaction << R"(,"inodes":)" << report.inodes << R"(,"extents":)" << report.extents
              << R"(,"data_bytes":)" << report.data_bytes << R"(,"live_slots":)" << report.live_slots
              << R"(,"free_slots":)" << report.free_slots << R"(,"planned":)" << report.planned << R"(,"repaired":)"
              << report.repaired << R"(,"findings":[)";
    bool first = true;
    for (const auto& finding : report.findings)
    {
        std::cout << (first ? "" : ",") << json_quote(finding);
        first = false;
    }
    std::cout << "]}\n";
    require(report.clean(), errc::corrupt, "filesystem has unresolved findings");
}

void grow(const invocation& in, const std::string& id)
{
    int first = 4;
    while (first < in.argc && std::string_view(in.argv[first]).starts_with("--"))
    {
        const std::string_view flag = in.argv[first++];
        if (flag != "--apply" && first < in.argc)
        {
            ++first;
        }
    }
    const std::vector<std::string> options(in.argv + 4, in.argv + first);
    const growth_request request(options);
    offline_set members(in, first, true);
    shora_fs::growth_plan plan;
    {
        auto array = members.open();
        require_idle(array);
        const shora_fs fs(array, id, shora_fs::mode::check);
        plan = fs.plan_growth(request.zones, request.pages);
    }
    if (request.apply && plan.changed())
    {
        {
            auto array = members.open(true);
            require_idle(array);
            shora_fs fs(array, id, shora_fs::mode::mount);
            require(fs.plan_growth(request.zones, request.pages) == plan, errc::resource, "growth plan changed");
            plan = fs.grow(request.zones, request.pages);
        }
        auto array = members.open();
        const shora_fs fs(array, id, shora_fs::mode::check);
        const auto current = fs.plan_growth(0, 0);
        require(
            current.pool_zones == plan.target_pool_zones && current.volume_zones == plan.target_volume_zones
                && current.metadata_pages == plan.target_metadata_pages
                && current.capacity_bytes == plan.target_capacity_bytes,
            errc::corrupt,
            "growth did not persist"
        );
    }
    std::cout << request.json(plan) << '\n';
}

// A physical pass covers the array, independent of how many shoraFS
// volumes it contains. Never open it through the writable recovery path.
void media(const invocation& in)
{
    const bool repair = std::string_view(in.argv[3]) == "--repair";
    offline_set members(in, repair ? 4 : 3);
    auto devices = open_zoned_members(members.paths, repair);
    auto store = checkpoint_store::assemble(devices.metadata, repair);
    require(!repair || store.members().size() == members.paths.size(), errc::invalid, "expected the exact member set");
    const auto result = stripe_array::audit_media(std::move(store), std::move(devices.data), repair);
    std::cout << std::boolalpha << R"({"complete":)" << result.complete << R"(,"clean":)" << result.clean()
              << R"(,"verified":)" << result.verified << R"(,"zones":)" << result.zones << R"(,"stripes":)"
              << result.stripes << R"(,"map_pages":)" << result.map_pages << R"(,"index_pages":)" << result.index_pages
              << R"(,"tails":)" << result.tails << R"(,"checkpoint_errors":)" << result.checkpoint_errors
              << R"(,"journal_errors":)" << result.journal_errors << R"(,"replica_errors":)" << result.replica_errors
              << R"(,"shard_errors":)" << result.shard_errors << R"(,"pointer_errors":)" << result.pointer_errors
              << R"(,"missing_members":)" << result.missing_members << R"(,"uncorrectable":)" << result.uncorrectable
              << R"(,"repaired_replicas":)" << result.repaired_replicas << R"(,"repaired_zones":)"
              << result.repaired_zones << "}\n";
    require(result.clean(), errc::corrupt, "unresolved native media errors");
}

void log_operation(const invocation& in, const std::string& id, std::string_view op)
{
    const bool bind = op == "log-bind";
    std::optional<std::uint32_t> block;
    int first = 4;
    const bool profile = op == "log-detach" && std::string_view(in.argv[first]) == "--profile";
    first += profile;
    if (bind && std::string_view(in.argv[first]) == "--log-block")
    {
        require(in.argc > first + 1, errc::invalid, "expected --log-block 512 or 4096");
        block = small_number(in.argv[first + 1]);
        require(*block == 512 || *block == 4096, errc::invalid, "expected --log-block 512 or 4096");
        first += 2;
    }
    require(in.argc >= first + 3, errc::invalid, "expected two log files or --single FILE, then native members");
    const bool single = std::string_view(in.argv[first]) == "--single";
    offline_set members(in, first + 2);
    auto devices = open_zoned_members(members.paths, true);
    write_log::devices logs{file_device::open_log(in.argv[single ? first + 1 : first], true), nullptr};
    if (!single)
    {
        logs[1] = file_device::open_log(in.argv[first + 1], true);
    }
    if (op == "log-repair")
    {
        const auto report = write_log_fence::repair(devices, id, logs);
        std::cout << scrub_json(report) << '\n';
        require(report.resolved(), errc::corrupt, "unresolved native media errors");
        return;
    }
    write_log_fence::arena_plan plan;
    if (bind)
    {
        using mode = write_log_fence::mode;
        const auto config =
            write_log_fence::bind(devices, id, logs, single ? mode::single : mode::mirror, block, &plan);
        block = config.alignment;
    }
    else
    {
        write_log_fence::progress done;
        if (profile)
        {
            using clock = std::chrono::steady_clock;
            done = [start = clock::now()](std::string_view stage) mutable
            {
                const auto now = clock::now();
                const std::chrono::duration<double> elapsed = now - start;
                std::cerr << "log-detach " << stage << ' ' << elapsed.count() << " s\n";
                start = now;
            };
        }
        write_log_fence::detach(devices, id, logs, done);
    }
    std::cout << std::boolalpha << R"({"volume":)" << json_quote(id) << R"(,"bound":)" << bind;
    if (block)
    {
        std::cout << R"(,"log_block":)" << *block << R"(,"metadata_pages":)" << plan.pages << R"(,"live_slots":)"
                  << plan.live_slots << R"(,"log_overwrites":)" << plan.overwrites
                  << R"(,"recommended_metadata_pages":)" << plan.recommended_pages;
        if (plan.pages < plan.recommended_pages)
        {
            std::cout << R"(,"hint":"File slots can pace distinct 4 KiB overwrites early. )";
            if (plan.recommended_pages > paged_index::max_pages)
            {
                std::cout << R"(The estimate exceeds the arena limit. Consider a smaller log.")";
            }
            else
            {
                std::cout << R"(Allow --metadata-pages )" << plan.recommended_pages
                          << R"( plus file growth. Drain and detach before growing.")";
            }
        }
    }
    std::cout << "}\n";
}

void filesystem(const invocation& in)
{
    const std::string_view op = in.argv[2];
    if (op == "admin")
    {
        require(in.argc >= 5, errc::invalid, "missing mounted filesystem command");
        std::vector<std::string> args{"fs"};
        args.insert(args.end(), in.argv + 4, in.argv + in.argc);
        std::cout << control_request(in.argv[3], args) << '\n';
        return;
    }
    if (op == "log-create")
    {
        const bool block = in.argc == 6 && std::string_view(in.argv[3]) == "--block";
        const bool allocate = in.argc == 6 && std::string_view(in.argv[3]) == "--preallocate";
        require(in.argc == 5 || block || allocate, errc::invalid, "expected [--preallocate|--block] PATH BYTES");
        const auto bytes = number(in.argv[in.argc - 1]);
        const auto* path = in.argv[in.argc - 2];
        require(bytes >= 6 * write_log::block_bytes, errc::bounds, "write log too small");
        if (block)
        {
            file_device::initialize_block_log(path, bytes);
        }
        const auto log = block      ? file_device::open_log(path, true)
                         : allocate ? file_device::create_allocated_log(path, bytes)
                                    : file_device::create(path, bytes);
        std::cout << R"({"identity":)" << json_quote(log->identity()) << R"(,"bytes":)" << bytes << "}\n";
        return;
    }
    if (op == "media")
    {
        media(in);
        return;
    }
    require(in.argc >= 5, errc::invalid, "expected a filesystem command and member list");
    const std::string id = in.argv[3];
    if (op == "log-bind" || op == "log-detach" || op == "log-repair")
    {
        log_operation(in, id, op);
        return;
    }
    if (op == "list" || op == "read")
    {
        bounded_output(in, id, op == "list");
        return;
    }
    if (op == "grow")
    {
        grow(in, id);
        return;
    }
    const bool repair = op == "fsck" && std::string_view(in.argv[4]) == "--repair";
    offline_set members(in, repair ? 5 : 4, repair);
    if (op == "status")
    {
        status(members, id);
        return;
    }
    require(op == "fsck", errc::invalid, "unknown filesystem command");
    check(members, id, repair);
}
} // namespace

void add_fs_commands(std::vector<command>& commands)
{
    commands.push_back({{"fs"}, [](const invocation& in) { return in.command == "fs" && in.argc >= 4; }, filesystem});
}
} // namespace tau::shora::cli
