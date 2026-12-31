#include "../../apps/shorafs/logged_mount.hpp"
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>

namespace tau::shora::test
{
namespace
{
using mode = logged_session::mode;
constexpr auto page = 4_KiB;
constexpr std::uint64_t old_file = 2, stream = 3, other = 4;

struct volume
{
    v9_rig rig;
    std::shared_ptr<v9_media> media;
    std::shared_ptr<v9_device> leg;

    volume()
        : rig({raid_layout::raid10, 4}, 7, 128_MiB, {4096, 8192, 8192, 0, 0})
        , media(std::make_shared<v9_media>("leg", 1_GiB))
    {
        {
            auto array = rig.create(5, 64_KiB);
            array->create_volume("vol", 5);
            shora_fs fs(*array, "vol", shora_fs::mode::format, 12288, 3);
            for (const auto* name : {"old", "stream", "other"})
            {
                fs.create(name);
            }
            const byte_buffer chunk(1_MiB, 200);
            for (unsigned i = 0; i < 12; ++i)
            {
                fs.write(old_file, i * chunk.size(), chunk);
                fs.write(other, i * chunk.size(), chunk);
            }
            fs.sync();
        }
        rig.restart();
        leg = std::make_shared<v9_device>(media, rig.metadata.scheduler);
        write_log_fence::bind(members(), "vol", logs(), write_log_fence::mode::single);
        logged_session fs(members(), "vol", logs(), mode::writable);
        fs.drain();
        fs.close();
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    write_log::devices logs() const
    {
        return {leg};
    }
};

// Leave a little reserved space behind a refused append. A later and
// smaller one would fit, but it must not overtake. Inline writes may.
void ordered_retry()
{
    using namespace std::chrono_literals;
    const volume disk;
    cli::logged_mount fs(disk.members(), "vol", disk.logs(), true, 1_MiB, false);
    std::promise<void> entered;
    std::promise<void> release;
    const auto resume = release.get_future().share();
    std::atomic<bool> first = false;
    std::atomic<bool> stalled = false;
    auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
    std::optional<cli::log_maintenance> worker;
    std::atomic<unsigned> sequence = 0;
    unsigned names = 0;
    const auto write = [&](std::uint64_t ino, std::uint64_t at, std::size_t bytes)
    {
        const byte_buffer data(bytes, static_cast<std::uint8_t>(ino));
        unsigned order = 0;
        auto lock = worker->acquire(false, true);
        worker->request(
            lock,
            [&]
            {
                order = ++sequence;
                fs.write(ino, at, data, false);
            }
        );
        return order;
    };
    const auto retries = [&]
    {
        const auto lock = worker->acquire(true);
        return fs.log_stats().retries;
    };
    barrier = [&]
    {
        if (first.exchange(false))
        {
            entered.set_value();
            // The assertion count belongs to the main thread.
            stalled = resume.wait_for(40s) != std::future_status::ready;
        }
    };
    // Enough namespace edits start a turn without any dirty image, so
    // that no append can divert to the log. The first turn may have to
    // finish recovery.
    const auto create = [&](unsigned count)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            auto lock = worker->acquire();
            worker->request(lock, [&] { fs.create(std::to_string(names++), shora_fs::root, {}); });
        }
    };
    const auto turns = [&]
    {
        const auto lock = worker->acquire(true);
        return fs.log_stats().batches;
    };
    worker.emplace(fs);
    create(128);
    for (unsigned i = 0; i < 1500 && !turns(); ++i)
    {
        std::this_thread::sleep_for(10ms);
    }
    check(turns(), "no first turn");
    first = true;
    create(256);
    const bool held = entered.get_future().wait_for(15s) == std::future_status::ready;
    std::future<unsigned> large;
    std::future<unsigned> small;
    bool passed = false;
    unsigned inlined = 0;
    if (held)
    {
        for (unsigned i = 0; i < 15; ++i)
        {
            write(stream, i * 1_MiB, 1_MiB);
        }
        write(stream, 15_MiB, 512_KiB);
        const auto refused = [&](unsigned count, auto& client)
        {
            for (unsigned i = 0; i < 1500 && retries() < count; ++i)
            {
                if (client.wait_for(10ms) == std::future_status::ready)
                {
                    return false;
                }
            }
            return retries() >= count;
        };
        const auto before = static_cast<unsigned>(retries());
        large = std::async(std::launch::async, write, stream, 15_MiB + 512_KiB, 1_MiB);
        passed = !refused(before + 1, large);
        small = std::async(std::launch::async, write, other, 0, 256_KiB);
        passed |= !refused(before + 2, small);
        inlined = write(old_file, page, page);
    }
    release.set_value();
    check(held && !stalled, "no installation");
    const auto older = large.get();
    const auto later = small.get();
    barrier = {};
    check(!passed && older < later, "a later append overtook a refused one");
    check(inlined, "an inline write waited for the appends");
    {
        const auto lock = worker->acquire(true);
        fs.sync();
    }
    worker.reset();
    fs.finish(true);
}
} // namespace

void logged_turn_tests()
{
    if (per_request_durability)
    {
        return;
    }
    ordered_retry();
}
} // namespace tau::shora::test
