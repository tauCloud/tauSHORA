// Disposable-VM ublk transport. Default mode is volatile; --native connects
// the persistent native engine to designated file or Linux zoned members.
#include "pool_control.hpp"
#include "ublk_export.hpp"

int main(int argc, char** argv)
{
    using namespace tau::shora::lab;
    try
    {
        ensure(
            argc >= 3 && std::string(argv[1]) == "--disposable-vm",
            "usage: shora_ublk_lab --disposable-vm DEVICE_ID [--cache-file PATH] [--control SOCKET] [--range FIRST "
            "COUNT] [--read-depth 1..32] [--native-write-cache [--verify-on-read [--native-batch-mib 1..256]]] "
            "[--probe-grow | --delete-dead | --pool VOLUME GROUPS | --pool-read-only VOLUME GROUPS | --pool-block "
            "VOLUME GROUPS | --pool-block-read-only VOLUME GROUPS | --pool-xfs DATA METADATA GROUPS | "
            "--pool-xfs-read-only DATA METADATA GROUPS | --native VOLUME FILE... | --block VOLUME FILE... | --xfs "
            "DATA_VOLUME METADATA_VOLUME FILE... | --xfs-read-only DATA_VOLUME METADATA_VOLUME FILE...]"
        );
        std::string cache_path;
        std::string control_path;
        std::optional<std::pair<std::uint32_t, std::uint32_t>> range;
        std::optional<unsigned> read_depth;
        bool buffered = false;
        auto verification = tau::shora::stripe_verification::on_commit;
        std::optional<unsigned> batch_mib;
        while (argc > 3)
        {
            std::string option = argv[3];
            int consumed = 0;
            if (option == "--cache-file" || option == "--control")
            {
                ensure(argc >= 6, "option requires a path and an export mode");
                auto& path = option == "--control" ? control_path : cache_path;
                ensure(path.empty(), "duplicate export option");
                path = argv[4];
                consumed = 2;
            }
            else if (option == "--native-write-cache")
            {
                ensure(!buffered, "duplicate --native-write-cache");
                buffered = true;
                consumed = 1;
            }
            else if (option == "--verify-on-read")
            {
                ensure(verification == tau::shora::stripe_verification::on_commit, "duplicate --verify-on-read");
                verification = tau::shora::stripe_verification::on_read;
                consumed = 1;
            }
            else if (option == "--native-batch-mib")
            {
                ensure(argc >= 6 && !batch_mib, "--native-batch-mib requires one size in MiB");
                batch_mib = control_small(argv[4]);
                ensure(*batch_mib >= 1 && *batch_mib <= 256, "native batch must be 1..256 MiB");
                consumed = 2;
            }
            else if (option == "--read-depth")
            {
                ensure(argc >= 6 && !read_depth, "--read-depth requires one queue depth");
                read_depth = control_small(argv[4]);
                ensure(*read_depth >= 1 && *read_depth <= 32, "read depth must be 1..32");
                consumed = 2;
            }
            else if (option == "--range")
            {
                ensure(argc >= 7 && !range, "range requires FIRST COUNT and an export mode");
                range = {{control_small(argv[4]), control_small(argv[5])}};
                ensure(range->second, "range count must be positive");
                consumed = 3;
            }
            else
            {
                break;
            }
            for (int i = 3; i + consumed <= argc; ++i)
            {
                argv[i] = argv[i + consumed];
            }
            argc -= consumed;
        }
        auto mode = argc > 3 ? std::string(argv[3]) : std::string{};
        bool pool_pair = argc >= 6 && (mode == "--pool-xfs" || mode == "--pool-xfs-read-only");
        bool pool_block = mode == "--pool-block" || mode == "--pool-block-read-only";
        bool pool_mode = argc >= 6 && (mode == "--pool" || mode == "--pool-read-only" || pool_pair || pool_block);
        bool read_only = argc >= 6
                         && (mode == "--xfs-read-only" || mode == "--pool-read-only" || mode == "--pool-xfs-read-only"
                             || mode == "--pool-block-read-only");
        bool paired = pool_pair || (read_only && !pool_mode) || (argc >= 8 && std::string(argv[3]) == "--xfs");
        bool block = argc >= 7 && std::string(argv[3]) == "--block";
        bool persistent = pool_mode || paired || block || (argc >= 7 && std::string(argv[3]) == "--native");
        ensure(control_path.empty() || pool_mode, "control socket requires a pool export");
        ensure(
            verification == tau::shora::stripe_verification::on_commit || buffered,
            "--verify-on-read requires --native-write-cache"
        );
        ensure(
            !batch_mib || verification == tau::shora::stripe_verification::on_read,
            "--native-batch-mib requires --verify-on-read"
        );
        ensure(
            !buffered || (mode == "--xfs" || mode == "--native"),
            "--native-write-cache requires a writable native export"
        );
        ensure(!read_depth || pool_block || block, "--read-depth requires a conventional block export");
        ensure(!range || (pool_mode && !pool_block), "range requires a zoned pool export");
        ensure(cache_path.empty() || block || paired || pool_block, "cache requires a conventional block export");
        bool delete_dead = argc == 4 && std::string(argv[3]) == "--delete-dead";
        bool probe_grow = argc == 4 && !delete_dead;
        ensure(persistent || argc == 3 || probe_grow || delete_dead, "invalid backend arguments");
        ensure(!probe_grow || std::string(argv[3]) == "--probe-grow", "unknown lab option");
        std::ifstream marker("/etc/taushora-disposable-vm");
        std::ifstream vendor("/sys/class/dmi/id/sys_vendor");
        std::string name;
        std::getline(vendor, name);
        ensure(geteuid() == 0 && marker.good() && name == "QEMU", "requires the designated disposable QEMU VM");
        std::size_t used = 0;
        auto id = std::stoul(argv[2], &used);
        ensure(
            used == std::strlen(argv[2]) && id >= 20 && id <= (paired ? 30U : 31U),
            "lab device IDs must be 20..31, including the paired ID"
        );
        file_descriptor control{open("/dev/ublk-control", O_RDWR | O_CLOEXEC)};
        ensure(control.fd >= 0, "cannot open ublk control");
        // Queue workers inherit this flag. They must be able to drain the
        // exported filesystem's writeback while writing its backing files.
        if (!delete_dead && prctl(PR_SET_IO_FLUSHER, 1L, 0L, 0L, 0L) < 0)
        {
            throw std::system_error(errno, std::generic_category(), "set ublk I/O flusher (requires CAP_SYS_RESOURCE)");
        }
        io_ring ctrl;
        if (delete_dead)
        {
            ublksrv_ctrl_dev_info prior{};
            ensure(
                admin(ctrl, control.fd, UBLK_U_CMD_GET_DEV_INFO, static_cast<unsigned>(id), &prior, sizeof(prior)) == 0
                    && confirmed_dead(prior),
                "refusing to remove a live, initializing, quiesced or foreign device"
            );
            ensure(
                admin(ctrl, control.fd, UBLK_U_CMD_DEL_DEV, static_cast<unsigned>(id)) == 0,
                "delete dead device failed"
            );
            return 0;
        }
        std::vector<std::unique_ptr<export_backend>> backends;
        std::shared_ptr<pool_session> managed_pool;
        if (pool_mode)
        {
            std::vector<native_session> sessions;
            for (int i = pool_pair ? 6 : 5; i < argc;)
            {
                std::vector<std::string> paths;
                while (i < argc && std::string(argv[i]) != "--group")
                {
                    paths.emplace_back(argv[i++]);
                }
                ensure(!paths.empty(), "empty pool member group");
                sessions.push_back(open_native(paths, read_only));
                if (i < argc)
                {
                    ++i;
                    ensure(i < argc, "empty final pool member group");
                }
            }
            auto session = std::make_shared<pool_session>(std::move(sessions), read_only, pool_block);
            managed_pool = session;
            if (pool_pair)
            {
                ensure(std::string(argv[4]) != argv[5], "pool data and metadata must use different volumes");
                backends.push_back(
                    std::make_unique<pool_backend>(
                        argv[4],
                        session,
                        range ? range->first : 0,
                        range ? range->second : 0
                    )
                );
                backends.push_back(std::make_unique<block_export_backend>(argv[5], session));
            }
            else if (pool_block)
            {
                backends.push_back(std::make_unique<block_export_backend>(argv[4], session, read_depth));
            }
            else
            {
                backends.push_back(
                    std::make_unique<pool_backend>(
                        argv[4],
                        session,
                        range ? range->first : 0,
                        range ? range->second : 0
                    )
                );
            }
        }
        else if (persistent)
        {
            std::vector<std::string> paths;
            for (int i = paired ? 6 : 5; i < argc; ++i)
            {
                paths.emplace_back(argv[i]);
            }
            auto session = open_native(paths, read_only);
            if (block)
            {
                backends.push_back(std::make_unique<block_export_backend>(argv[4], session.array, false, read_depth));
            }
            else
            {
                ensure(
                    !paired || std::string(argv[4]) != argv[5],
                    "XFS data and metadata must use different native volumes"
                );
                // Conservatively reserve every non-data logical zone for other
                // uses. Unlimited file geometry remains unlimited; finite
                // geometry fails closed if no data-export budget remains.
                auto reserved =
                    paired ? session.array->report_zones().size() - session.array->report_volume(argv[4]).size() : 0;
                auto data = std::make_unique<native_backend>(
                    argv[4],
                    session,
                    static_cast<std::uint32_t>(reserved),
                    read_only,
                    buffered,
                    verification,
                    batch_mib.value_or(64)
                );
                auto write_buffer = data->write_buffer();
                backends.push_back(std::move(data));
                if (paired)
                {
                    auto metadata = std::make_unique<block_export_backend>(argv[5], session.array, read_only);
                    metadata->set_realtime_buffer(std::move(write_buffer));
                    backends.push_back(std::move(metadata));
                }
            }
        }
        else
        {
            backends.push_back(std::make_unique<volatile_backend>());
        }
        std::shared_ptr<tau::shora::record_cache> cache;
        if (!cache_path.empty())
        {
            try
            {
                cache = tau::shora::record_cache::open(tau::shora::file_device::open(cache_path, true));
                for (auto& backend : backends)
                {
                    if (auto* block_backend = dynamic_cast<block_export_backend*>(backend.get()))
                    {
                        block_backend->set_cache(cache);
                    }
                }
                std::cout << "cache_mode=disposable-write-through cache_slots=" << cache->stats().slots << '\n';
            }
            catch (const tau::shora::error& error)
            {
                std::cerr << "optional cache disabled: " << error.what() << '\n';
                cache.reset();
            }
            catch (const std::bad_alloc&)
            {
                std::cerr << "optional cache disabled: allocation failed" << '\n';
                cache.reset();
            }
        }
        __u64 features = 0;
        ensure(
            admin(ctrl, control.fd, UBLK_U_CMD_GET_FEATURES, UINT32_MAX, &features, sizeof(features)) == 0,
            "feature negotiation failed"
        );
        std::cout << "negotiated_features=" << features << '\n';
        std::signal(SIGTERM, signal_stop);
        std::signal(SIGINT, signal_stop);
        std::signal(SIGUSR1, signal_grow);
        std::signal(SIGUSR2, signal_resume);
        std::vector<std::unique_ptr<ublk_export>> exports;
        try
        {
            for (auto& backend : backends)
            {
                exports.push_back(
                    std::make_unique<ublk_export>(
                        ctrl,
                        control.fd,
                        static_cast<unsigned>(id + exports.size()),
                        persistent,
                        std::move(backend)
                    )
                );
                exports.back()->start(features, probe_grow);
                ensure(!stopped, "export startup interrupted");
            }
            for (const auto& device : exports)
            {
                device->announce();
            }
            if (paired)
            {
                std::cout << "paired native/block exports ready; pid=" << getpid() << '\n';
            }
            std::unique_ptr<tau::shora::control_server> control_server;
            if (!control_path.empty())
            {
                control_server = std::make_unique<tau::shora::control_server>(
                    control_path,
                    [&](const auto& args)
                    {
                        return pool_control_command(
                            args,
                            *managed_pool,
                            managed_pool,
                            exports,
                            ctrl,
                            control.fd,
                            features
                        );
                    }
                );
                std::cout << "control_socket=" << control_path << '\n';
            }
            auto& maintenance = exports.front()->backend();
            bool maintenance_failed = false;
            while (!stopped)
            {
                if (control_server)
                {
                    control_server->poll();
                }
                for (const auto& device : exports)
                {
                    if (device->failed())
                    {
                        stopped = 1;
                    }
                }
                if (resume_requested.exchange(0))
                {
                    try
                    {
                        maintenance.resume_maintenance();
                        maintenance_failed = false;
                    }
                    catch (const std::exception& error)
                    {
                        std::cerr << "cannot resume rebuild: " << error.what() << '\n';
                        maintenance_failed = true;
                    }
                }
                if (!maintenance_failed)
                {
                    try
                    {
                        maintenance.maintain();
                    }
                    catch (const std::exception& error)
                    {
                        std::cerr << "background maintenance stopped; reassembly required: " << error.what() << '\n';
                        maintenance_failed = true;
                    }
                }
                if (grow_requested.exchange(0))
                {
                    if (probe_grow)
                    {
                        maintenance.grow();
                        auto result = admin(
                            ctrl,
                            control.fd,
                            update_size_command,
                            static_cast<unsigned>(id),
                            nullptr,
                            0,
                            total_sectors * 2
                        );
                        std::cout << "direct_grow_result=" << result << '\n';
                        probe_grow = false;
                    }
                    else
                    {
                        std::cout << "direct growth not enabled or already attempted" << '\n';
                    }
                }
                usleep(100000);
            }
        }
        catch (...)
        {
            for (auto& device : exports)
            {
                device->stop();
            }
            throw;
        }
        for (auto& device : exports)
        {
            device->stop();
        }
        for (auto& device : exports)
        {
            device->cleanup();
        }
        for (const auto& device : exports)
        {
            device->backend().finish();
        }
        for (const auto& device : exports)
        {
            device->backend().close();
        }
        for (const auto& device : exports)
        {
            ensure(!device->failed(), "ublk worker terminated unexpectedly");
        }
        if (cache)
        {
            auto s = cache->stats();
            std::cout << "cache_stats hits=" << s.hits << " misses=" << s.misses << " writes=" << s.writes
                      << " corrupt=" << s.corrupt << " errors=" << s.errors << " enabled=" << s.enabled << '\n';
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "ublk lab: " << e.what() << '\n';
        return 1;
    }
}
