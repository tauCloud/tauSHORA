#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <utility>

namespace tau::shora::test
{
// Included after the storage fixtures in main.cpp.
void control_socket_tests()
{
    auto pattern = (std::filesystem::temp_directory_path() / "taushora-control-XXXXXX").string();
    auto* directory = mkdtemp(pattern.data());
    check(directory != nullptr, "private control directory");

    struct directory_cleanup
    {
        std::string path;

        explicit directory_cleanup(std::string directory)
            : path(std::move(directory))
        {
        }

        directory_cleanup(const directory_cleanup&) = delete;
        directory_cleanup& operator=(const directory_cleanup&) = delete;

        ~directory_cleanup()
        {
            std::filesystem::remove_all(path);
        }
    } cleanup{directory};

    const auto path = std::string(directory) + "/admin";
    auto identity = [](const std::vector<std::string>& args) { return args.at(0); };
    rejects([&] { control_server server("relative", identity); });
    chmod(directory, 0755);
    rejects([&] { control_server server(path, identity); });
    chmod(directory, 0700);
    {
        std::ofstream file(path);
        file << "retain";
    }
    rejects([&] { control_server server(path, identity); });
    check(std::filesystem::file_size(path) == 6, "existing path retained");
    std::filesystem::remove(path);
    std::atomic<unsigned> dispatched{0};
    std::exception_ptr background;
    {
        control_server server(
            path,
            [&](const auto& args)
            {
                ++dispatched;
                if (args[0] == "error")
                {
                    throw error(errc::resource, "expected lease conflict");
                }
                if (args[0] == "large-error")
                {
                    throw std::runtime_error(std::string(100000, 'e'));
                }
                if (args[0] == "large-result")
                {
                    return std::string(100000, 'r');
                }
                return args.at(0) + ":" + args.at(1);
            }
        );
        struct stat info{};
        check(stat(path.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600, "control socket permissions");
        rejects([&] { control_server duplicate(path, identity); });
        std::jthread service(
            [&](const std::stop_token& stop)
            {
                try
                {
                    while (!stop.stop_requested())
                    {
                        server.poll();
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }
                catch (...)
                {
                    background = std::current_exception();
                }
            }
        );
        check(
            control_request(path, {"with spaces", "$literal;\nvalue"}) == "with spaces:$literal;\nvalue",
            "control arguments preserve bytes"
        );
        check(
            control_request(path, {std::string(4096, 'a'), std::string(4096, 'b')})
                == std::string(4096, 'a') + ":" + std::string(4096, 'b'),
            "control payload exceeds metadata string limit"
        );
        try
        {
            (void)control_request(path, {"error"});
            check(false, "server error must propagate");
        }
        catch (const error& error)
        {
            check(error.code == errc::resource, "control retains domain error code");
        }
        try
        {
            (void)control_request(path, {"large-error"});
            check(false, "large error must propagate");
        }
        catch (const error& error)
        {
            check(
                error.code == errc::io && std::string(error.what()).size() == control_server::max_packet - 128,
                "bounded large error retains code and message"
            );
        }
        rejects([&] { control_request(path, {"large-result"}); });
        auto before = dispatched.load();
        rejects([&] { control_request(path, {}); });
        rejects([&] { control_request(path, std::vector<std::string>(65, "arg")); });
        rejects([&] { control_request(path, std::vector<std::string>(64, std::string(4096, 'a'))); });
        rejects([&] { control_request(path, {std::string(4097, 'a')}); });
        rejects([&] { control_request(path, {std::string("a\0b", 3)}); });
        rejects([&] { control_request(path, {"x"}, 0); });
        for (std::size_t bytes : {std::size_t{7}, control_server::max_packet + 1})
        {
            int peer = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
            check(peer >= 0, "raw control socket");
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
            check(connect(peer, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "raw control connect");
            timeval timeout{5, 0};
            setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            byte_buffer malformed(bytes, 0x31);
            auto sent = send(peer, malformed.data(), malformed.size(), MSG_NOSIGNAL);
            check(std::cmp_equal(sent, malformed.size()), "malformed packet sent");
            std::array<std::uint8_t, control_server::max_packet> buffer{};
            auto got = recv(peer, buffer.data(), buffer.size(), 0);
            close(peer);
            check(got > 0, "malformed control packet receives error");
            auto payload = unframe(std::span(buffer).first(static_cast<std::size_t>(got)));
            decoder reply{payload};
            check(
                reply.string() == "tauSHORA-control-reply" && reply.u32() == 1 && reply.u32() != 0,
                "malformed packet rejected"
            );
        }
        check(dispatched == before, "invalid requests never dispatch mutations");
        check(control_request(path, {"still", "alive"}) == "still:alive", "listener survives invalid requests");
        service.request_stop();
        service.join();
        if (background)
        {
            std::rethrow_exception(background);
        }
    }
    check(!std::filesystem::exists(path), "owned socket removed on shutdown");
    {
        control_server server(
            path,
            [&](const auto&)
            {
                ++dispatched;
                return "committed";
            }
        );
        auto before = dispatched.load();
        rejects([&] { control_request(path, {"mutate"}, 20); });
        check(dispatched == before, "timeout does not run or retry command on client");
        server.poll();
        check(dispatched == before + 1, "disconnected request may commit once");
        server.poll();
        check(dispatched == before + 1, "disconnected request is never replayed");
        std::filesystem::rename(path, path + ".old");
        {
            std::ofstream file(path);
            file << "replacement";
        }
    }
    check(std::filesystem::is_regular_file(path), "cleanup preserves replacement path identity");
}

void live_pool_lease_tests()
{
    for (auto config : layouts)
    {
        pool_rig rig({config, config});
        auto pool = storage_pool::create(rig.create(0), "live-leases");
        pool->add_group(rig.create(1));
        pool->create_volume("v", 2);
        pool->create_volume("other", 1);
        auto original = pool->volumes().at("v");
        auto lease = pool->acquire_volume("v");
        auto other = pool->acquire_volume("other");
        rejects([&] { pool->grow_volume("v", 1); });
        rejects([&] { pool->grow_volume("v", 1, other); });
        pool->write("v", 0, byte_buffer(512, 41), lease);
        pool->grow_volume("v", 1, lease);
        auto grown = pool->volumes().at("v");
        check(grown.uuid == original.uuid && grown.extents.size() == 3, "leased growth retains volume identity");
        check(
            grown.extents[0].group == original.extents[0].group && grown.extents[0].zone == original.extents[0].zone,
            "leased growth retains existing mapping"
        );
        check(pool->read("v", 0, 1) == byte_buffer(512, 41), "leased growth retains acknowledged data");
        auto target = pool->groups()[1].id;
        rejects([&] { pool->begin_move("v", 0, target); });
        rejects([&] { pool->begin_move("v", 0, target, other, true); });
        pool->begin_move("v", 0, target, lease, true);
        check(pool->move_status() && pool->move_status()->paused, "move intent starts paused atomically");
        rejects([&] { pool->write("v", 1, byte_buffer(512, 42), lease); });
        pool->write("v", pool->report_volume("v")[1].start, byte_buffer(512, 43), lease);
        lease.reset();
        other.reset();
        pool.reset();
        rig.restart();
        pool = rig.pool();
        check(pool->move_status() && pool->move_status()->paused, "paused intent survives reopen");
        pool->cancel_move();
        auto stable = pool->acquire_volume("v", true);
        rejects([&] { pool->grow_volume("v", 1, stable); });
        rejects([&] { pool->begin_move("v", 0, target, stable, true); });
        stable.reset();
        lease = pool->acquire_volume("v");
        pool->begin_move("v", 0, target, lease, true);
        pool->pause_move(false);
        finish_pool_move(*pool);
        check(pool->read("v", 0, 1) == byte_buffer(512, 41), "owner-authorized migration retains data");
    }
}

void control_concurrency_tests()
{
    auto pattern = (std::filesystem::temp_directory_path() / "taushora-cas-XXXXXX").string();
    auto* directory = mkdtemp(pattern.data());
    check(directory != nullptr, "concurrent control directory");

    struct directory_cleanup
    {
        std::string path;

        explicit directory_cleanup(std::string directory)
            : path(std::move(directory))
        {
        }

        directory_cleanup(const directory_cleanup&) = delete;
        directory_cleanup& operator=(const directory_cleanup&) = delete;

        ~directory_cleanup()
        {
            std::filesystem::remove_all(path);
        }
    } cleanup{directory};

    const auto path = std::string(directory) + "/admin";
    std::uint64_t sequence = 0;
    std::thread::id owner;
    std::exception_ptr service_error;
    std::atomic<unsigned> acknowledged{0};
    std::atomic<unsigned> stale{0};
    std::atomic<unsigned> bad{0};
    control_server server(
        path,
        [&](const auto& args)
        {
            require(std::this_thread::get_id() == owner, errc::io, "handler escaped owning event loop");
            if (args.at(0) == "status")
            {
                return std::to_string(sequence);
            }
            require(args.at(1) == std::to_string(sequence), errc::resource, "stale sequence");
            return std::to_string(++sequence);
        }
    );
    std::jthread service(
        [&](const std::stop_token& stop)
        {
            owner = std::this_thread::get_id();
            try
            {
                while (!stop.stop_requested())
                {
                    server.poll();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            catch (...)
            {
                service_error = std::current_exception();
            }
        }
    );
    {
        std::vector<std::jthread> clients;
        clients.reserve(8);
        for (unsigned i = 0; i < 8; ++i)
        {
            clients.emplace_back(
                [&]
                {
                    for (unsigned j = 0; j < 40; ++j)
                    {
                        try
                        {
                            auto expected = j ? control_request(path, {"status"}) : "0";
                            (void)control_request(path, {"mutate", expected});
                            ++acknowledged;
                        }
                        catch (const error& error)
                        {
                            if (error.code == errc::resource)
                            {
                                ++stale;
                            }
                            else
                            {
                                ++bad;
                            }
                        }
                        catch (...)
                        {
                            ++bad;
                        }
                    }
                }
            );
        }
    }
    service.request_stop();
    service.join();
    if (service_error)
    {
        std::rethrow_exception(service_error);
    }
    check(!bad && acknowledged + stale == 320, "concurrent clients receive success or explicit stale precondition");
    check(
        stale >= 7 && sequence == acknowledged && sequence > 0,
        "competing sequence claims never duplicate a mutation"
    );
}
} // namespace tau::shora::test
