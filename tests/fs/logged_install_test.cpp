#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>
#include <numeric>
#include <random>

namespace tau::shora::test
{
namespace
{
using mode = logged_session::mode;
using policy = power_cut_policy;
constexpr auto page = 4_KiB;
constexpr unsigned large = 8192;

struct installation
{
    v9_rig rig;
    std::array<std::shared_ptr<v9_media>, 2> media;
    std::array<std::shared_ptr<v9_device>, 2> legs;
    write_log::binding binding;
    std::uint64_t arena;

    explicit installation(raid_layout layout, std::uint32_t unit = 64_KiB, bool groups = false)
        : rig({layout, 4}, 7, groups ? 512_MiB : 128_MiB, {4096, 4096, 4096, 0, 0})
    {
        {
            auto array = rig.create(5, unit);
            array->create_volume("vol", 5);
            arena = array->metadata_bytes();
            shora_fs fs(*array, "vol", shora_fs::mode::format, groups ? 49152 : 12288, 3);
            fs.create("file");
            fs.sync();
        }
        rig.restart();
        for (unsigned i = 0; i < 2; ++i)
        {
            media[i] = std::make_shared<v9_media>("leg" + std::to_string(i), 4_GiB);
            legs[i] = std::make_shared<v9_device>(media[i], rig.metadata.scheduler);
        }
        binding = write_log_fence::bind(members(), "vol", logs());
        logged_session fs(members(), "vol", logs(), mode::writable);
        fs.rename("file", "seed");
        fs.drain();
    }

    installation(const installation& live, policy how, std::size_t seed = 0)
        : rig(live.rig.fork(how, seed))
        , binding(live.binding)
        , arena(live.arena)
    {
        for (unsigned i = 0; i < 2; ++i)
        {
            media[i] = std::make_shared<v9_media>(*live.media[i]);
            live.legs[i]->cut_into(*media[i], how, device_seed(seed, 2, i));
            legs[i] = std::make_shared<v9_device>(media[i], rig.metadata.scheduler);
        }
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    write_log::devices logs() const
    {
        return {legs[0], legs[1]};
    }
};

void scatter(logged_session& fs, unsigned count, unsigned pass)
{
    for (unsigned i = 0; i < count; ++i)
    {
        const auto pos = i * 7919U % count;
        fs.write(2, pos * 2ULL * page, byte_buffer(page, static_cast<std::uint8_t>(1 + (pos + pass) % 251)));
    }
    fs.sync();
}

void verify(const auto& fs, unsigned pages, unsigned pass, unsigned changed = UINT_MAX)
{
    check(fs.stat(2)->allocated == pages * page, "bad allocation after installation");
    for (unsigned pos = 0; pos < pages; ++pos)
    {
        auto want = byte_buffer(page, static_cast<std::uint8_t>(1 + (pos + (pos < changed ? pass : 0)) % 251));
        if (pos + 1 < pages)
        {
            want.resize(2 * page);
        }
        check(fs.read(2, pos * 2ULL * page, 2 * page) == want, "lost scattered page or hole");
    }
}

void step(logged_session& fs, unsigned count, bool group = false)
{
    std::mutex mutex;
    std::unique_lock guard(mutex);
    if (group)
    {
        fs.enable_pipeline(mutex, io::backend::inline_only);
        while (fs.remap_pending())
        {
            fs.background_step(guard, count, true);
        }
    }
    const auto result = fs.background_step(guard, fs.background_budget(), count != large);
    check(result.pages == count && result.edits == 1 && result.appends == 1 && !result.carried, "short large turn");
    check(fs.stats().applied == fs.stats().visible && !fs.stats().reserved_pages, "incomplete retirement");
}

// Use the full map so the certificate needs a prepared shard. Leave
// one page past a seal to exercise the separate pack tail check too.
void parallel_install_reads(bool fail_tail)
{
    v9_rig disk({raid_layout::raid10, 4});
    {
        auto array = disk.create();
        array->create_volume("vol", 5);
        shora_fs fs(*array, "vol", shora_fs::mode::format, 12288, 3);
        fs.create("file");
        fs.sync();
    }
    disk.restart();
    zoned_file_set members{disk.metadata.devices, disk.devices};
    const auto log = std::make_shared<v9_device>(std::make_shared<v9_media>("leg", 64_MiB), disk.metadata.scheduler);
    const write_log::devices logs{log};
    write_log_fence::bind(members, "vol", logs, write_log_fence::mode::single);
    const auto clock = std::make_shared<timing_model>(
        4,
        timing_parameters{.seek_ns = 0, .rotation_ns = 0, .command_ns = 0, .realtime = true}
    );
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto timed = make_timed_member(clock, i, members.metadata[i], members.data[i]);
        members.data[i] = timed.data;
        members.metadata[i] = timed.metadata;
    }
    logged_session fs(members, "vol", logs, mode::writable);
    const byte_buffer block(page, 42);
    for (unsigned i = 0; i < 33; ++i)
    {
        fs.write(2, i * page, block);
    }
    fs.sync();

    struct rendezvous
    {
        std::atomic<unsigned> count = 0;
        std::promise<void> all;
        bool overlap = false;

        void arrive()
        {
            const auto index = ++count;
            if (index == 4)
            {
                all.set_value();
            }
            if (index == 1)
            {
                overlap = all.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready;
            }
        }
    };

    rendezvous preparation;
    rendezvous tail;
    // Ignore the initial recovery checkpoint before the data append.
    std::atomic<bool> appended = false;
    std::atomic<bool> pack = false;
    auto prepared = [](auto at)
    { return at < 2 * checkpoint_store::bank_size && at % checkpoint_store::bank_size == page; };
    for (unsigned i = 0; i < 4; ++i)
    {
        disk.simulated[i]->data.before_write = [&] { appended = true; };
        disk.simulated[i]->data.before_read = [&](auto, auto) { pack = true; };
        disk.metadata.simulated[i]->before_read = [&](auto at, auto)
        {
            if (appended && prepared(at))
            {
                preparation.arrive();
            }
            else if (pack && at >= checkpoint_store::media_size)
            {
                tail.arrive();
            }
        };
    }
    step(fs, 33);
    check(preparation.count == 4 && preparation.overlap, "serialized preparation readback");
    check(tail.count == 4 && tail.overlap, "serialized pack tail readback");
    check(fs.read(2, 32 * page, page) == block, "lost verified tail");

    // Fail a sibling on the next turn, before or after certification.
    // Neither failure permits even the first log head to advance.
    for (unsigned i = 33; i < 65; ++i)
    {
        fs.write(2, i * page, block);
    }
    fs.sync();
    const auto written = log->write_bytes;
    pack = false;
    bool injected = false;
    disk.metadata.simulated.back()->before_read = [&](auto at, auto)
    {
        if (fail_tail ? pack && at >= checkpoint_store::media_size : prepared(at))
        {
            injected = true;
            throw error(errc::io, "injected install verification failure");
        }
    };
    rejects([&] { step(fs, 32); });
    check(injected && log->write_bytes == written, "failed verification moved log floor");
    rejects([&] { fs.sync(); });
}

// Insert in the gaps on opposite sides of a large tree. A new leaf
// can change the allocation below an otherwise unchanged ancestor.
void scattered_paths()
{
    constexpr unsigned count = 1024;
    const installation disk(raid_layout::raid10);
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    scatter(fs, count, 0);
    const auto seed = fs.background_step(guard, count, true);
    check(seed.pages == count, "short sparse seed");
    // Up to 32 singleton slots share a leaf. Allow initial
    // descents, scan warmup and verified slot cache collisions.
    check(
        seed.verification_probes && seed.verification_probes < 6ULL * count,
        "repeated radix descent in verification"
    );
    const byte_buffer patch(page, 72);
    // Grow the sibling paths first so the next two inserts leave
    // the common ancestors at their old heights.
    for (const auto offset : {5 * page, 1541 * page})
    {
        fs.write(2, offset, patch);
    }
    check(fs.background_step(guard, count, true).pages == 2, "short sibling insertion");
    for (const auto offset : {page, 1537 * page})
    {
        fs.write(2, offset, patch);
    }
    auto result = fs.background_step(guard, count, true);
    check(result.pages == 2 && !result.refusals, "short insertion");
    check(result.keys < 32, "unchanged ancestors charged to the edit");
    check(fs.stat(2)->allocated == (count + 4) * page, "lost subtree growth");
    fs.punch_hole(2, 0, 1024 * page);
    check(fs.stat(2)->allocated == (count / 2 + 2) * page, "stale subtree allocation");
    fs.drain();
    fs.audit();
    const installation cold(disk, policy::drop_all);
    const logged_session replay(cold.members(), "vol", cold.logs(), mode::read_only);
    check(
        replay.read(2, page, page) == byte_buffer(page) && replay.read(2, 1537 * page, page) == patch,
        "lost sparse edits"
    );
}

// Reads between writes log access times. They must neither split a
// group nor get lost, also on a second inode and after a crash.
void grouped_attributes()
{
    constexpr unsigned count = 5120;
    const installation disk(raid_layout::raid10, 64_KiB, true);
    std::optional<logged_session::file> last;
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        const byte_buffer chunk(1_MiB, 29);
        for (unsigned i = 0; i < 32; ++i)
        {
            fs.append(2, chunk);
        }
        const auto other = fs.create("other").ino;
        fs.drain();
        fs.enable_pipeline(mutex, io::backend::inline_only);
        std::unique_lock guard(mutex);
        while (fs.remap_pending())
        {
            fs.background_step(guard, count, true);
        }
        for (unsigned i = 0; i < count; ++i)
        {
            fs.write(2, i * 7919ULL % 8192 * page, byte_buffer(page, static_cast<std::uint8_t>(1 + i % 251)));
            if (i % 100 == 50)
            {
                const auto before = fs.stats().visible;
                fs.touch_access(2);
                check(fs.stats().visible == before + 1, "no access time logged");
            }
            if (i % 1000 == 500)
            {
                const auto ino = fs.create("mixed-" + std::to_string(i)).ino;
                fs.append(ino, byte_buffer(16_KiB, 93));
                fs.append(other, byte_buffer(64_KiB, 41));
                shora_fs::attribute_change change{};
                change.mode = 0600U + i / 1000;
                fs.set_attributes(other, change);
            }
        }
        fs.sync();
        const auto result = fs.background_step(guard, fs.background_budget(), true);
        check(result.pages == count + 100 && result.edits == 1 && result.deltas, "creates or appends split a group");
        check(fs.stats().applied == fs.stats().visible, "attribute edits left behind");
        last = *fs.stat(2);
        check(last->attrs.atime_ns > 0 && (fs.stat(other)->attrs.mode & 0777U) == 0604, "lost attributes");
    }
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    check(fs.stat(2)->attrs == last->attrs, "lost grouped access time");
    check(fs.read(fs.lookup("other")->ino, 0, 320_KiB) == byte_buffer(320_KiB, 41), "lost grouped append");
    for (unsigned i = 500; i < count; i += 1000)
    {
        const auto ino = fs.lookup("mixed-" + std::to_string(i))->ino;
        check(fs.read(ino, 0, 16_KiB) == byte_buffer(16_KiB, 93), "lost grouped create");
    }
    for (unsigned i = 0; i < count; ++i)
    {
        check(
            fs.read(2, i * 7919ULL % 8192 * page, page) == byte_buffer(page, static_cast<std::uint8_t>(1 + i % 251)),
            "lost page beside an attribute edit"
        );
    }
    fs.audit();
}

// Fresh data belongs to the same link that the create introduces.
// Include both inline and continued names under two different parents.
void grouped_files()
{
    const installation disk(raid_layout::raid10, 64_KiB, true);
    std::uint64_t folder = 0;
    std::vector<unsigned> order(large);
    std::iota(order.begin(), order.end(), 0U);
    std::mt19937 rng(712); // NOLINT(bugprone-random-generator-seed) Reproduce name order.
    std::shuffle(order.begin(), order.end(), rng);
    const auto name = [](unsigned i)
    { return (i % 3 ? "file-" : "name-that-needs-an-extra-slot-") + std::to_string(i); };
    const auto parent = [&](unsigned i) { return i % 2 ? folder : logged_session::root; };
    const auto bytes = [](unsigned i) { return byte_buffer(page, static_cast<std::uint8_t>(1 + i % 251)); };
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        folder = fs.mkdir("dir").ino;
        fs.drain();
        fs.enable_pipeline(mutex, io::backend::inline_only);
        std::unique_lock guard(mutex);
        while (fs.remap_pending())
        {
            fs.background_step(guard, large, true);
        }
        for (auto i : order)
        {
            fs.write(fs.create(name(i), parent(i)).ino, 0, bytes(i));
        }
        fs.sync();
        check(fs.can_defer(), "cold creates bypassed coalescing");
        const auto result = fs.background_step(guard, fs.background_budget(), true);
        check(result.pages == large && result.edits == 1 && result.deltas, "split fresh file group");
        check(fs.stats().visible == fs.stats().applied, "missed fresh file frame");
        for (unsigned i = large; i < large + 512; ++i)
        {
            fs.write(fs.create(name(i), parent(i)).ino, 0, bytes(i));
            order.push_back(i);
        }
        fs.sync();
        const auto tail = fs.background_step(guard, fs.background_budget(), true);
        check(tail.pages == 512 && tail.edits == 1 && !tail.refusals, "split small file tail");
    }

    const installation cold(disk, policy::drop_all);
    {
        const logged_session fs(cold.members(), "vol", cold.logs(), mode::read_only);
        for (auto i : order)
        {
            const auto item = fs.lookup(name(i), parent(i));
            check(item && fs.read(item->ino, 0, page) == bytes(i), "lost fresh name or data");
        }
    }

    auto members = cold.members();
    const auto clock = std::make_shared<timing_model>(4);
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto timed = make_timed_member(clock, i, members.metadata[i], members.data[i]);
        members.data[i] = timed.data;
        members.metadata[i] = timed.metadata;
    }
    std::vector<std::string_view> stages;
    write_log_fence::detach(members, "vol", cold.logs(), [&](auto stage) { stages.push_back(stage); });
    check(std::ranges::count(stages, "stripes") == 3 && stages.back() == "finish", "missing detach verification");
    const auto io = clock->totals();
    check(io.reads < large && io.data_read_seeks < 512, "detach read each file or index page separately");
}

// The last non-reserve zone has room for 8,192 pages. Charge all
// but 512 so racing writers cannot fund another whole group.
void grouped_pressure()
{
    const installation disk(raid_layout::raid10, 64_KiB, true);
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    const byte_buffer chunk(1_MiB, 29);
    for (unsigned i = 0; i < 96; ++i)
    {
        fs.append(2, chunk);
    }
    fs.drain();
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock guard(mutex);
    constexpr unsigned spare = 512;
    scatter(fs, large - spare, 1);
    check(fs.stats().free_pages == spare, "wrong group headroom");
    const auto step = fs.background_step(guard, fs.background_budget(), true);
    check(step.pages == 4096 + spare && step.edits == 1, "group ignored racing write budget");
    fs.drain();
    fs.audit();
}

// Model a random permutation plus replacements and partial writes over
// a dense base. Interrupt before publication, after native submission
// and during the checkpoint. Keep the same byte oracle for every restart.
void grouped_replay(raid_layout layout)
{
    constexpr std::size_t count = 5120;
    const auto size = layout == raid_layout::raid5 ? 48_MiB : 32_MiB;
    const installation seed(layout, 64_KiB, true);
    {
        logged_session fs(seed.members(), "vol", seed.logs(), mode::writable);
        const byte_buffer chunk(1_MiB, 29);
        for (unsigned i = 0; i < size / chunk.size(); ++i)
        {
            fs.append(2, chunk);
        }
        fs.drain();
    }
    std::mt19937 rng(7159); // NOLINT(bugprone-random-generator-seed) Reproducible recovery trace.
    for (unsigned phase = 0; phase < 7; ++phase)
    {
        const installation disk(seed, policy::drop_all);
        byte_buffer expected(size, 29);
        std::vector<unsigned> order(large);
        std::iota(order.begin(), order.end(), 0U);
        std::shuffle(order.begin(), order.end(), rng);
        {
            std::mutex mutex;
            logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
            fs.enable_pipeline(mutex, io::backend::inline_only);
            std::unique_lock guard(mutex);
            while (fs.remap_pending())
            {
                fs.background_step(guard, count, true);
            }
            const auto put = [&](std::size_t at, std::size_t n)
            {
                const byte_buffer bytes(n, static_cast<std::uint8_t>(rng()));
                fs.write(2, at, bytes);
                std::ranges::copy(bytes, std::span(expected).subspan(at).begin());
            };
            for (auto pos : std::span(order).first(count))
            {
                if (pos == order[count / 2])
                {
                    const auto ino = fs.create("mixed").ino;
                    fs.append(ino, byte_buffer(16_KiB, 53));
                }
                put(pos * page, page);
            }
            fs.sync();
            std::stop_source stop;
            if (!phase)
            {
                stop.request_stop();
            }
            if (phase == 1)
            {
                disk.legs.front()->before_read = [&](auto, auto)
                {
                    if (!stop.stop_requested())
                    {
                        // Close must commit this overlapping suffix even
                        // if the installer never reaches certification.
                        const std::scoped_lock lock(mutex);
                        put(order.front() * page + 5, 123);
                        stop.request_stop();
                    }
                };
            }
            if (phase == 2)
            {
                disk.rig.metadata.simulated.front()->observe_write = [&](auto at, auto)
                {
                    if (at >= disk.arena)
                    {
                        stop.request_stop();
                    }
                };
            }
            bool refused = false;
            if (phase == 4)
            {
                disk.legs.front()->before_read = [&](auto, auto)
                {
                    if (!refused)
                    {
                        const std::scoped_lock lock(mutex);
                        try
                        {
                            put(0, 1_MiB);
                        }
                        catch (const logged_session::append_retry&)
                        {
                            refused = true;
                        }
                    }
                };
            }
            if (phase == 5)
            {
                disk.rig.simulated.front()->data.before_read = [&](auto, auto)
                {
                    if (!stop.stop_requested())
                    {
                        const std::scoped_lock lock(mutex);
                        put(0, 1_MiB);
                        check(fs.stats().queued_pages == 256, "no queued dependency");
                        put(0, page);
                        stop.request_stop();
                    }
                };
            }
            if (phase == 6)
            {
                // The certificate is durable. Recovery must verify the
                // whole range again before either lagging floor moves.
                disk.rig.simulated.front()->data.before_read = [&](auto, auto) { stop.request_stop(); };
            }
            const auto result = fs.background_step(guard, count + 4, true, {}, stop.get_token());
            disk.legs.front()->before_read = {};
            disk.rig.simulated.front()->data.before_read = {};
            disk.rig.metadata.simulated.front()->observe_write = {};
            check(result.stopped == (phase < 3 || phase == 6), "missed group shutdown");
            if (phase == 4)
            {
                check(refused && result.edits == 1 && result.pages <= 2560, "direct waiter behind a large group");
                put(0, 1_MiB);
                fs.sync();
            }
            else if (phase == 5)
            {
                check(result.pages == count + 4 && stop.stop_requested(), "abandoned a promised LBA");
                fs.sync();
            }
            else if (!result.stopped)
            {
                check(result.pages == count + 4 && result.edits == 1, "split grouped overwrite");
                for (unsigned i = 0; i < 128; ++i)
                {
                    put(order[rng() % count] * page + rng() % 32, 33 + rng() % (page - 64));
                }
                fs.sync();
            }
        }
        const installation cold(disk, policy::random_subset, rng());
        {
            auto legs = cold.logs();
            legs[phase % 2].reset();
            const logged_session degraded(cold.members(), "vol", legs, mode::read_only, 4_GiB);
            check(degraded.read(2, 0, expected.size()) == expected, "lost grouped bytes on survivor");
        }
        logged_session recovered(cold.members(), "vol", cold.logs(), mode::writable);
        check(recovered.read(2, 0, expected.size()) == expected, "lost grouped bytes on restart");
        const auto mixed = recovered.lookup("mixed")->ino;
        check(recovered.read(mixed, 0, 16_KiB) == byte_buffer(16_KiB, 53), "lost mixed create on restart");
        recovered.drain();
        recovered.audit();
        check(recovered.read(mixed, 0, 16_KiB) == byte_buffer(16_KiB, 53), "lost mixed create on drain");
        check(recovered.read(2, 0, expected.size()) == expected, "lost grouped bytes on drain");
    }
}

// A preceding native reference changes what a sync can acknowledge.
// Leave the sequencer free even while that checkpoint is stuck.
void held_flush()
{
    using namespace std::chrono_literals;
    installation disk(raid_layout::raid10);
    const byte_buffer chunk(1_MiB, 25);
    const byte_buffer small(page, 37);
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    fs.enable_pipeline(mutex);
    {
        const std::scoped_lock lock(mutex);
        fs.append(2, chunk);
    }
    const auto before = fs.stats().committed;
    std::promise<void> entered;
    std::promise<void> release;
    auto resume = release.get_future().share();
    std::atomic<bool> first = true;
    auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
    barrier = [&]
    {
        if (first.exchange(false))
        {
            entered.set_value();
            check(resume.wait_for(40s) == std::future_status::ready, "native flush timeout");
        }
    };
    auto worker = std::async(
        std::launch::async,
        [&]
        {
            std::unique_lock guard(mutex);
            return fs.background_step(guard, fs.background_budget(), true);
        }
    );
    const bool held = entered.get_future().wait_for(15s) == std::future_status::ready;
    std::promise<bool> observed;
    std::atomic<bool> readable = false;
    auto client = std::async(
        std::launch::async,
        [&]
        {
            const std::scoped_lock guard(mutex);
            // The reference still sat in a zone batch when the worker
            // took its read view for the checkpoint.
            readable = fs.read(2, 0, chunk.size()) == chunk;
            for (unsigned i = 0; i < logged_session::batch_pages; ++i)
            {
                fs.write(2, i * page, small);
            }
            // A funded append can join the inline group while the
            // previous reference still waits for its native barrier.
            fs.append(2, chunk);
            observed.set_value(fs.read(2, 0, page) == small && fs.stats().committed == before);
            fs.sync();
        }
    );
    auto observation = observed.get_future();
    const bool visible = observation.wait_for(15s) == std::future_status::ready && observation.get();
    const bool waiting = client.wait_for(10ms) == std::future_status::timeout;
    release.set_value();
    client.get();
    worker.get();
    barrier = {};
    check(readable, "native flush hid a visible reference");
    check(held && visible && waiting, "native flush stalled a write or let sync pass");
    check(fs.stats().committed == fs.stats().visible && fs.read(2, 0, page) == small, "lost replacement");
    check(fs.read(2, chunk.size(), chunk.size()) == chunk, "lost inline append");
}

// A sync passes a submitted queue and yields again to a direct write.
// The worker can start its own flush there, which only it may end.
void renewed_flush()
{
    using namespace std::chrono_literals;
    installation disk(raid_layout::raid10);
    const byte_buffer chunk(1_MiB, 25);
    std::mutex mutex;
    logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
    fs.enable_pipeline(mutex);
    std::unique_lock guard(mutex);
    scatter(fs, 48, 0);
    std::future<void> client;
    std::atomic<bool> synced = false;
    bool queued = false;
    auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
    barrier = [&]
    {
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock || queued)
        {
            return;
        }
        fs.append(2, chunk);
        queued = fs.stats().queued_pages == chunk.size() / page;
        std::promise<void> ready;
        client = std::async(
            std::launch::async,
            [&]
            {
                const std::scoped_lock own(mutex);
                ready.set_value();
                fs.sync();
                synced = true;
            }
        );
        lock.unlock();
        ready.get_future().get();
        // It holds the guard until it waits for the queue. This hook
        // runs below the array lock, so it must not block on the guard.
        while (!lock.try_lock())
        {
            std::this_thread::yield();
        }
    };
    fs.background_step(guard, 64, true);
    barrier = {};
    check(queued, "append was not queued");
    check(!fs.stats().queued_pages, "missing submission");
    // Each append yields the guard only while it submits. They collect in
    // one zone batch, so none of them has to wait for a device after that.
    for (unsigned i = 0; i < 6; ++i)
    {
        fs.append(2, chunk);
    }
    // It may also commit by itself in one of these gaps.
    const bool passed = synced;
    std::future<bool> waiter;
    std::atomic<bool> first = true;
    bool early = false;
    barrier = [&]
    {
        if (first.exchange(false))
        {
            std::this_thread::sleep_for(50ms);
            waiter = std::async(
                std::launch::async,
                [&]
                {
                    const std::scoped_lock own(mutex);
                    return fs.wait_for_flush();
                }
            );
            early = waiter.wait_for(50ms) == std::future_status::ready || (synced && !passed);
        }
    };
    fs.background_step(guard, 64, true);
    barrier = {};
    guard.unlock();
    check(waiter.valid(), "missing flush");
    check(waiter.get() && !early, "a waiting sync ended the flush of the worker");
    client.get();
    guard.lock();
    check(fs.stats().committed == fs.stats().visible, "missing commit");
    fs.drain();
    const auto size = fs.stat(2)->size;
    check(size == 95 * page + 7 * chunk.size(), "wrong size after the flush");
    check(fs.read(2, size - 7 * chunk.size(), chunk.size()) == chunk, "lost queued append");
    check(fs.read(2, size - chunk.size(), chunk.size()) == chunk, "lost last append");
    fs.audit();
}

// Hold a foreground publication on the first leg. In a member
// transfer it must yield the guard, and the installer must leave the
// log alone until it ends. Between two retirement slices the installer
// owns a frozen plan, so the same sync must keep the guard instead.
void foreground_publication(bool sliced)
{
    using namespace std::chrono_literals;
    installation disk(raid_layout::raid10);
    const byte_buffer replacement(page, 211);
    constexpr unsigned count = 512; // several retirement slices
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        fs.enable_pipeline(mutex, io::backend::inline_only);
        {
            const std::scoped_lock lock(mutex);
            scatter(fs, count, 0);
        }
        std::promise<void> entered;
        std::promise<void> intruded;
        auto intrusion = intruded.get_future();
        std::atomic<bool> held = false;
        std::atomic<bool> first = true;
        std::atomic<bool> started = false;
        std::atomic<bool> yielded = false;
        std::atomic<bool> overlapped = false;
        std::atomic<std::thread::id> owner{};
        const auto observe = [&]
        {
            if (std::this_thread::get_id() != owner.load())
            {
                if (held && !overlapped.exchange(true))
                {
                    intruded.set_value();
                }
                return;
            }
            if (first.exchange(false))
            {
                held = true;
                entered.set_value();
                // Only a defect ends this wait early.
                intrusion.wait_for(300ms);
                held = false;
            }
        };
        disk.legs[0]->before_write = observe;
        disk.legs[0]->before_barrier = observe;
        std::future<void> client;
        const auto publish = [&]
        {
            if (started.exchange(true))
            {
                return;
            }
            client = std::async(
                std::launch::async,
                [&]
                {
                    const std::scoped_lock lock(mutex);
                    owner = std::this_thread::get_id();
                    fs.write(2, 0, replacement);
                    fs.sync(true);
                }
            );
            check(entered.get_future().wait_for(30s) == std::future_status::ready, "missing foreground publication");
            const std::unique_lock probe(mutex, std::try_to_lock);
            yielded = probe.owns_lock();
        };
        auto& barrier = disk.rig.metadata.simulated.front()->before_barrier;
        if (!sliced)
        {
            barrier = publish;
        }
        {
            std::unique_lock guard(mutex);
            const auto between = sliced ? std::function<void()>(publish) : std::function<void()>{};
            const auto result = fs.background_step(guard, count, true, between);
            check(result.pages == count, "short turn beside a publication");
        }
        barrier = {};
        check(client.valid(), "no publication beside the installer");
        client.get();
        disk.legs[0]->before_write = {};
        disk.legs[0]->before_barrier = {};
        check(!overlapped, "installer used the log during a foreground publication");
        check(yielded != sliced, sliced ? "sync yielded a frozen plan" : "sync held the guard in a member transfer");
        const std::scoped_lock lock(mutex);
        check(fs.stats().committed == fs.stats().visible, "missing foreground commit");
    }
    // Nothing flushed after the sync returned. Its data must survive.
    installation cut(disk, policy::drop_all);
    logged_session cold(cut.members(), "vol", cut.logs(), mode::writable);
    check(cold.read(2, 0, page) == replacement, "lost a foreground commit");
    cold.drain();
    check(cold.read(2, 0, page) == replacement, "lost a foreground commit on drain");
    cold.audit();
}

void held_readback()
{
    using namespace std::chrono_literals;
    installation disk(raid_layout::raid10);
    const byte_buffer block(page, 41);
    const byte_buffer replacement(page, 83);
    const byte_buffer chunk(1_MiB, 72);
    {
        logged_session seed(disk.members(), "vol", disk.logs(), mode::writable);
        for (unsigned i = 0; i < 16; ++i)
        {
            seed.append(2, chunk);
        }
        seed.drain();
        for (unsigned i = 0; i < 2048; ++i)
        {
            seed.write(2, i * 8_KiB, block);
        }
        seed.close();
    }
    const auto before = disk.legs.front()->read_bytes;
    const auto disks = std::make_shared<timing_model>(
        4,
        timing_parameters{
            .transfer_bytes_per_second = 250_MiB,
            .seek_ns = 0,
            .rotation_ns = 0,
            .command_ns = 0,
            .realtime = true
        }
    );
    auto members = disk.members();
    std::promise<void> parallel;
    std::promise<void> release;
    auto resume = release.get_future().share();
    std::atomic<unsigned> arrived = 0;
    std::atomic<bool> stalled = false;
    for (unsigned i = 0; i < 4; ++i)
    {
        auto lane = std::make_shared<native_io_counts>();
        lane->before_read = [&]
        {
            if (++arrived == 2)
            {
                parallel.set_value();
            }
            if (resume.wait_for(40s) != std::future_status::ready)
            {
                stalled = true;
            }
        };
        auto data = std::make_shared<counted_zoned_device>(members.data[i], lane);
        const auto timed = make_timed_member(disks, i, members.metadata[i], data);
        members.data[i] = timed.data;
        members.metadata[i] = timed.metadata;
    }
    {
        std::mutex mutex;
        logged_session fs(members, "vol", disk.logs(), mode::writable);
        check(disk.legs.front()->read_bytes - before < 17_MiB, "writable open reread the suffix");
        fs.enable_pipeline(mutex);
        auto worker = std::async(
            std::launch::async,
            [&]
            {
                std::unique_lock guard(mutex);
                return fs.background_step(guard, fs.background_budget(), true);
            }
        );
        const bool overlap = parallel.get_future().wait_for(15s) == std::future_status::ready;
        const auto held = disks->totals();
        auto client = std::async(
            std::launch::async,
            [&]
            {
                const std::scoped_lock guard(mutex);
                const auto file = fs.create("first").ino;
                // Cross the ordinary burst limit. Even a single queued
                // reference here would make sync wait for the pack.
                for (unsigned i = 0; i < 9; ++i)
                {
                    fs.append(file, chunk);
                }
                fs.write(2, 0, replacement);
                fs.sync();
                return fs.read(2, 0, page) == replacement && fs.read(file, 8_MiB, chunk.size()) == chunk
                       && fs.stats().committed == fs.stats().visible && !fs.stats().referenced_pages;
            }
        );
        const auto ready = client.wait_for(15s);
        const auto commands = disks->totals() - held;
        std::optional<installation> cut;
        if (overlap && ready == std::future_status::ready)
        {
            cut.emplace(disk, policy::drop_all);
        }
        release.set_value();
        const auto result = worker.get();
        check(
            overlap && !stalled && ready == std::future_status::ready && client.get(),
            "held pack verification blocked foreground"
        );
        check(!commands.commands, "foreground used a held member");
        logged_session recovery(cut->members(), "vol", cut->logs(), mode::read_only);
        check(recovery.read(3, 8_MiB, chunk.size()) == chunk && recovery.read(2, 0, page) == replacement, "lost sync");
        check(result.pages && result.pages <= 1024 && fs.stats().dirty_bytes >= chunk.size(), "unbounded turn");
        check(!disks->totals().data_reads, "scattered placement read old data");
        fs.close();
    }
    const installation cold(disk, policy::drop_all);
    logged_session replay(cold.members(), "vol", cold.logs(), mode::writable);
    check(replay.read(3, 0, chunk.size()) == chunk && replay.read(2, 0, page) == replacement, "lost racing group");
    replay.drain();
    replay.check();
}

// The only damaged bytes are in the overwritten page. The old mapping
// still needs that shard for the two retained pieces.
void superseded_damage(std::uint32_t unit)
{
    const installation disk(raid_layout::raid10, unit);
    const byte_buffer patch(page, 29);
    byte_buffer data(128_KiB, 83);
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        fs.write(2, 0, data);
        fs.drain();
        fs.write(2, 2 * page, patch);
        fs.drain();
        std::ranges::copy(patch, data.begin() + 2 * page);
    }
    installation lost(disk, policy::drop_all);
    for (auto i : {0U, 2U})
    {
        auto& member = *lost.rig.media[i];
        check(!member.pages.empty(), "missing old mirror");
        const auto at = member.pages.begin()->first * page + (unit == page ? page : 2 * page) + 17;
        check(member.read(at, 1).front() == 83, "wrong old page");
        member.corrupt(at);
        if (i == 0)
        {
            disk.rig.media[i]->corrupt(at);
        }
    }
    {
        const logged_session fs(disk.members(), "vol", disk.logs(), mode::read_only);
        check(fs.read(2, 0, data.size()) == data, "retained slice did not recover from mirror");
    }
    const auto report = write_log_fence::repair(disk.members(), "vol", disk.logs());
    check(report.resolved() && report.repaired_shards == 1, "missed superseded damage");
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        fs.audit();
        check(fs.read(2, 0, data.size()) == data, "repair lost retained data");
    }
    {
        const logged_session fs(lost.members(), "vol", lost.logs(), mode::read_only);
        check(fs.read(2, 2 * page, page) == patch, "lost replacement with damaged old proof");
        rejects([&] { fs.read(2, page, page); });
    }
    const logged_session fs(lost.members(), "vol", lost.logs(), mode::read_only);
    rejects([&] { fs.check(); });
}
} // namespace

void logged_install_tests()
{
    if (per_request_durability)
    {
        return;
    }
    scattered_paths();
    parallel_install_reads(false);
    parallel_install_reads(true);
    grouped_pressure();
    grouped_attributes();
    grouped_files();
    held_flush();
    renewed_flush();
    foreground_publication(false);
    foreground_publication(true);
    held_readback();
    superseded_damage(64_KiB);
    superseded_damage(4_KiB); // The failed page is in a different native shard.
    const installation disk(raid_layout::raid10);
    {
        const installation warm(disk, policy::drop_all);
        logged_session fs(warm.members(), "vol", warm.logs(), mode::writable);
        for (unsigned i = 0; i < 32; ++i)
        {
            fs.write(2, i * page, byte_buffer(page, 1));
            fs.write(2, i * page, byte_buffer(page, 2));
        }
        for (unsigned i = 32; i < 160; ++i)
        {
            fs.write(2, i * page, byte_buffer(page, 3));
        }
        std::mutex mutex;
        std::unique_lock guard(mutex);
        unsigned placed = 0;
        for (unsigned turn = 0; turn < 5 && placed < 128; ++turn)
        {
            const auto result = fs.background_step(guard, fs.background_budget());
            placed += result.pages;
            check(fs.stats().retained_bytes == 32 * page, "forced a hot prefix below pressure");
        }
        check(placed == 128, "hot prefix stalled cold placement");
    }
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        // End the last rewrite exactly at the evacuation reserve. Each
        // full-zone rewrite must spend only its outstanding charges.
        for (unsigned pass = 0; pass < 4; ++pass)
        {
            scatter(fs, large, pass);
            const auto before = fs.stats();
            check(
                before.reserved_pages == large && before.free_pages == (3ULL - pass) * large,
                "wrong charge before installation"
            );
            const auto first = disk.rig.metadata.scheduler->events;
            std::array<std::uint64_t, 4> reads{};
            for (unsigned m = 0; m < 4; ++m)
            {
                reads[m] = disk.rig.metadata.simulated[m]->reads + disk.rig.simulated[m]->data.reads;
            }
            step(fs, large);
            check(fs.stats().free_pages == before.free_pages, "wrong space after retirement");
            const auto& trace = disk.rig.metadata.scheduler->trace;
            for (unsigned m = 0; m < 4; ++m)
            {
                const auto prefix = "disk-" + std::to_string(m);
                const auto commands = [&](const std::string& op)
                {
                    return std::ranges::count_if(
                        std::span(trace).subspan(first),
                        [&](const auto& event) { return event.starts_with(prefix + op); }
                    );
                };
                const auto total = disk.rig.metadata.simulated[m]->reads + disk.rig.simulated[m]->data.reads - reads[m];
                check(
                    commands(":advance-wp") == 8 && commands(":write:") <= 14 && total <= 16,
                    "large turn I/O amplification"
                );
                // The bare sparse simulator has two separate flush domains.
                check(commands(":flush") == 2 && commands(":fua:") == 1, "extra checkpoint barrier");
            }
        }
        try
        {
            fs.write(2, 0, byte_buffer(page, 7));
            check(false, "overcommitted last zone");
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "wrong admission error");
        }
    }
    const installation cold(disk, policy::drop_all);
    logged_session fs(cold.members(), "vol", cold.logs(), mode::writable);
    check(!fs.stats().free_pages, "lost evacuation reserve on restart");
    verify(fs, large, 3);
}

namespace
{
enum class shape
{
    singletons,
    moved,
    slices,
    grouped,
    continued,
    fragmented
};

void install_cuts(unsigned layout, shape tree)
{
    constexpr std::array layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
    const bool slices = tree == shape::slices || tree == shape::fragmented;
    const bool group = tree == shape::grouped || tree == shape::continued;
    const unsigned count = group                       ? 4097
                           : tree == shape::moved      ? 928
                           : tree == shape::fragmented ? 2
                           : slices                    ? 64
                                                       : 2048;
    const unsigned seed = tree == shape::continued ? large : tree == shape::moved ? 1024 : count;
    byte_buffer expected;
    if (slices)
    {
        expected.resize(2ULL * count * page + 256_KiB - 17, 67);
    }
    const auto verify_cut = [&](const logged_session& fs)
    {
        if (slices)
        {
            check(fs.read(2, 0, expected.size() + page) == expected, "lost slice or partial tail across cut");
        }
        else
        {
            verify(fs, seed, 1, count);
        }
    };
    const installation base(layouts.at(layout), 64_KiB, group);
    if (tree == shape::continued)
    {
        // The old root is already a suffix. Another append replaces
        // its partial last leaf and some previously redirected slots.
        logged_session fs(base.members(), "vol", base.logs(), mode::writable);
        fs.truncate(2, (2ULL * seed - 1) * page);
        fs.drain();
        scatter(fs, seed, 0);
        step(fs, seed, true);
    }
    {
        logged_session fs(base.members(), "vol", base.logs(), mode::writable);
        if (slices)
        {
            fs.write(2, 0, expected);
            fs.drain();
            if (tree == shape::fragmented)
            {
                // Rewrite the first singleton and split its neighbour
                // under a shared path. The right subtree stays intact.
                for (unsigned i = 0; i < 16; ++i)
                {
                    const auto at = i * 4ULL * page;
                    const byte_buffer patch(page, 90 + i);
                    fs.write(2, at, patch);
                    std::ranges::copy(patch, std::span(expected).subspan(at).begin());
                }
                fs.drain();
            }
            for (unsigned i = 0; i < count; ++i)
            {
                std::ranges::fill(std::span(expected).subspan(2ULL * i * page, page), static_cast<std::uint8_t>(2 + i));
            }
        }
        else if (tree == shape::grouped)
        {
            // One image past the old pack size, including a partial stripe.
            fs.truncate(2, (2ULL * count - 1) * page);
            fs.drain();
        }
        else if (!group)
        {
            scatter(fs, seed, 0);
            step(fs, seed);
        }
        scatter(fs, count, 1);
    }
    // Both legs have acknowledged the new bytes. The first cut is
    // immediately before any member write, the last at the second head.
    const installation control(base, policy::drop_all);
    std::size_t first = 0;
    {
        logged_session fs(control.members(), "vol", control.logs(), mode::writable);
        first = control.rig.metadata.scheduler->events;
        std::uint64_t bytes = 0;
        auto& member = *control.rig.metadata.simulated.front();
        member.observe_write = [&](auto at, auto size)
        {
            if (at >= control.arena)
            {
                bytes += size;
            }
        };
        step(fs, count, group);
        member.observe_write = {};
        if (tree == shape::moved)
        {
            // Thirty changed leaves and three ancestors. One more
            // resident leaf moves with its parent after reopen.
            check(bytes == 34 * page, "missing leaf relocation");
        }
    }
    const auto& trace = control.rig.metadata.scheduler->trace;
    for (const auto* leg : {"leg0:fua:", "leg1:fua:"})
    {
        check(
            std::ranges::count_if(std::span(trace).subspan(first), [&](const auto& e) { return e.starts_with(leg); })
                == 2,
            "missing release phase"
        );
    }
    for (auto site = first; site < trace.size(); ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            const installation live(base, policy::drop_all);
            auto& scheduler = *live.rig.metadata.scheduler;
            scheduler.plan = fault_plan{site, fault, 513};
            try
            {
                logged_session fs(live.members(), "vol", live.logs(), mode::writable);
                step(fs, count, group);
                check(false, "missed large install cut");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.events == site + 1, "wrong install cut");
            }
            for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
            {
                const installation cold(live, how, site + 13);
                logged_session fs(cold.members(), "vol", cold.logs(), mode::writable);
                verify_cut(fs);
                const auto stats = fs.stats();
                check(
                    (stats.reserved_pages == 0 || stats.reserved_pages == count)
                        && write_log::inspect(cold.binding, cold.logs()).selected.floor.lsn == stats.applied,
                    "partial install or early release"
                );
                if (how == policy::drop_all && fault == fault_kind::crash_before)
                {
                    fs.drain();
                    verify_cut(fs);
                    fs.audit();
                }
            }
        }
    }
    std::cout << trace.size() - first << " sites, " << (trace.size() - first) * 16 << " images\n";
}
} // namespace

void logged_delta_tests()
{
    if (per_request_durability)
    {
        return;
    }
    installation disk(raid_layout::raid10, 64_KiB, true);
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        scatter(fs, large, 0);
        step(fs, large);
    }
    std::uint64_t address = 0;
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        // One change in every other slot, across the whole old tree.
        constexpr unsigned count = large / 2 + 1;
        for (unsigned i = 0; i < count; ++i)
        {
            fs.write(2, (i * 2 % large + i / (large / 2)) * 2ULL * page, byte_buffer(page, 253));
        }
        fs.sync();
        auto& member = *disk.rig.metadata.simulated.front();
        std::uint64_t written = 0;
        member.observe_write = [&](auto at, auto size)
        {
            if (at >= disk.arena)
            {
                if (!address)
                {
                    address = at;
                }
                written += size;
            }
        };
        step(fs, count, true);
        member.observe_write = {};
        check(address && written < 180 * page, "rewrote scattered leaves");
    }
    {
        installation damaged(disk, policy::drop_all);
        damaged.rig.metadata.media.front()->corrupt(address + 17);
        const auto report = write_log_fence::repair(damaged.members(), "vol", damaged.logs());
        check(report.resolved() && report.repaired_metadata == 1, "missed damaged slot delta");
        write_log_fence::detach(damaged.members(), "vol", damaged.logs());
        auto array = damaged.rig.open(false);
        const shora_fs ordinary(*array, "vol", shora_fs::mode::check);
        check(ordinary.read(2, 0, page) == byte_buffer(page, 253), "lost delta on detach");
        check(ordinary.read(2, 6 * page, page) == byte_buffer(page, 4), "lost base on detach");
    }
    // Enough room for another grouped ticket but not two. With
    // no backlog the worker can still make progress one slice at a time.
    {
        const installation idle(disk, policy::drop_all);
        logged_index_cache cache;
        cache.suffix_pairs = 300000;
        cache.files = 16;
        std::mutex mutex;
        logged_session fs(idle.members(), "vol", idle.logs(), mode::writable, {}, shora_fs::unix_ns, 0, cache);
        fs.enable_pipeline(mutex, io::backend::inline_only);
        std::unique_lock guard(mutex);
        while (fs.remap_pending())
        {
            fs.background_step(guard);
        }
        const auto before = fs.stats();
        unsigned slices = 0;
        while (fs.idle_fold_due())
        {
            const auto result = fs.background_step(guard);
            check(result.fold && !result.edits && ++slices < 128, "stalled idle fold");
        }
        check(
            slices > 1 && before.applied == fs.stats().applied && before.visible == fs.stats().visible,
            "idle fold moved anchors or missed slices"
        );
        check(fs.read(2, 0, page) == byte_buffer(page, 253), "lost an idle delta");
        fs.audit();
    }
    // Writes can arrive between slices. Finish the fold before pausing.
    {
        const installation begun(disk, policy::drop_all);
        logged_index_cache cache;
        cache.suffix_pairs = 300000;
        cache.files = 16;
        std::mutex mutex;
        logged_session fs(begun.members(), "vol", begun.logs(), mode::writable, {}, shora_fs::unix_ns, 0, cache);
        fs.enable_pipeline(mutex, io::backend::inline_only);
        std::unique_lock guard(mutex);
        while (fs.remap_pending())
        {
            fs.background_step(guard);
        }
        check(fs.idle_fold_due() && fs.background_step(guard).fold, "missed first idle slice");
        for (unsigned i = 0; i < 128; ++i)
        {
            fs.write(2, i * page, byte_buffer(page, 91));
        }
        fs.sync();
        unsigned slices = 0;
        for (;;)
        {
            const bool deferred = fs.can_defer();
            if (!fs.background_step(guard, logged_session::batch_pages, true).fold)
            {
                break;
            }
            check(!deferred && ++slices < 128, "paused an unfinished fold");
        }
        check(slices > 1, "missed later fold slices");
        check(fs.read(2, 127 * page, page) == byte_buffer(page, 91), "lost a write between slices");
    }
    // A reader on the old view sees none of the slots that the new
    // table replaces. Read unchanged neighbors of every changed page.
    {
        const installation shared(disk, policy::drop_all);
        std::mutex mutex;
        logged_session fs(shared.members(), "vol", shared.logs(), mode::writable);
        fs.enable_pipeline(mutex, io::backend::inline_only);
        std::unique_lock guard(mutex);
        constexpr unsigned count = 64;
        for (unsigned i = 0; i < count; ++i)
        {
            fs.write(2, i * 64ULL * page, byte_buffer(page, 99));
        }
        fs.sync();
        unsigned checked = 0;
        bool reading = false;
        for (const auto& member : shared.rig.simulated)
        {
            member->data.before_read = [&](auto, auto)
            {
                if (reading || guard.owns_lock())
                {
                    return;
                }
                const std::scoped_lock lock(mutex);
                reading = true;
                for (unsigned i = 0; i < count; ++i)
                {
                    const auto pos = i * 32 + 3;
                    const auto want = byte_buffer(page, static_cast<std::uint8_t>(1 + pos % 251));
                    check(fs.read(2, pos * 2ULL * page, page) == want, "the old view saw a new slot");
                }
                reading = false;
                ++checked;
            };
        }
        check(fs.background_step(guard, count, true).deltas && checked, "no read during a delta turn");
        for (const auto& member : shared.rig.simulated)
        {
            member->data.before_read = {};
        }
        fs.audit();
    }
    // The borrowed view must stay valid while a namespace or data edit
    // replaces chunks. Return the highest slots, then grow through them.
    {
        std::mutex mutex;
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        fs.enable_pipeline(mutex, io::backend::inline_only);
        std::unique_lock guard(mutex);
        const auto flush = [&]
        {
            fs.sync();
            while (fs.stats().applied != fs.stats().visible)
            {
                const auto turn = fs.background_step(guard, 64, true);
                check(!turn.fold && (turn.deltas || turn.remap), "ordinary turn folded slot deltas");
            }
        };
        const auto ino = fs.create("new").ino;
        fs.append(ino, byte_buffer(16_KiB, 41));
        flush();
        fs.rename("new", "renamed");
        fs.append(ino, byte_buffer(256_KiB, 16));
        flush();
        fs.truncate(ino, 37);
        fs.touch_access(ino);
        flush();
        fs.unlink("renamed");
        flush();
        const auto other = fs.create("other").ino;
        fs.write(other, 0, byte_buffer(1_MiB, 67));
        check(fs.drain().deltas, "foreground drain folded the index");
        fs.zero_range(other, page, 128_KiB, true);
        fs.write(other, 0, byte_buffer(2 * page, 71));
        flush();
        fs.audit();
    }
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        const auto ino = fs.lookup("other")->ino;
        check(!fs.lookup("renamed") && !fs.lookup("new"), "revived a freed slot");
        check(fs.read(ino, 0, 2 * page) == byte_buffer(2 * page, 71), "lost reused slot");
        check(fs.read(ino, 2 * page, page) == byte_buffer(page), "lost native zero range");
        check(fs.read(ino, 256_KiB, page) == byte_buffer(page, 67), "lost direct reference");
        fs.audit();
    }
    // A relatime frame after each aligned two- or four-page change
    // must not stop the trial at the ordinary width.
    for (const unsigned width : {2, 4})
    {
        // Start on a fresh zone with space for the whole group.
        const installation aligned(raid_layout::raid10, 64_KiB, true);
        logged_session fs(aligned.members(), "vol", aligned.logs(), mode::writable);
        fs.truncate(2, large * page);
        fs.drain();
        for (unsigned i = 0; i < large; i += width)
        {
            fs.write(2, i * page, byte_buffer(width * page, 32 + width));
            fs.touch_access(2);
        }
        fs.sync();
        step(fs, large, true);
    }
    const installation repeated(raid_layout::raid10, 64_KiB, true);
    for (unsigned pass = 1; pass <= 2; ++pass)
    {
        logged_session fs(repeated.members(), "vol", repeated.logs(), mode::writable);
        if (pass == 1)
        {
            fs.truncate(2, (2ULL * large - 1) * page);
            fs.drain();
        }
        scatter(fs, large, pass);
        step(fs, large, true);
    }
    const installation cold(repeated, policy::drop_all);
    logged_session fs(cold.members(), "vol", cold.logs(), mode::writable);
    verify(fs, large, 2);
    fs.audit();
    check(fs.collect(), "failed to collect superseded base");
    fs.touch_access(2);
    check(fs.drain().deltas, "collection folded the index");
    fs.audit();
    verify(fs, large, 2);
}

void logged_fold_cuts()
{
    if (per_request_durability)
    {
        return;
    }
    constexpr unsigned count = 512;
    std::uint64_t address = 0;
    const installation seed(raid_layout::raid10, 64_KiB, true);
    {
        logged_session fs(seed.members(), "vol", seed.logs(), mode::writable);
        fs.truncate(2, (2ULL * count - 1) * page);
        fs.drain();
        scatter(fs, count, 1);
        step(fs, count, true);
        const auto old = fs.create("old").ino;
        fs.write(old, 0, byte_buffer(page, 73));
        auto& member = *seed.rig.metadata.simulated.front();
        member.observe_write = [&](auto at, auto)
        {
            if (at >= seed.arena && !address)
            {
                address = at;
            }
        };
        check(fs.drain().deltas && address, "no suffix for cut test");
        member.observe_write = {};
    }
    enum class action
    {
        edit,
        fold,
        carry,
        collect,
        repair,
        detach
    };
    for (auto task : {action::edit, action::fold, action::carry, action::collect, action::repair, action::detach})
    {
        const bool detach = task == action::detach;
        const installation base(seed, policy::drop_all);
        const bool changed = task == action::edit || task == action::fold;
        if (task == action::repair)
        {
            base.rig.metadata.media.front()->corrupt(address + 17);
        }
        if (task == action::carry || task == action::collect)
        {
            logged_session fs(base.members(), "vol", base.logs(), mode::writable);
            const auto old = fs.lookup("old")->ino;
            if (task == action::carry)
            {
                fs.write(old, 0, byte_buffer(2 * page, 92));
                fs.sync();
            }
            else
            {
                const byte_buffer empty(1_MiB);
                for (unsigned i = 0; i < 30; ++i)
                {
                    fs.append(old, empty);
                }
                fs.drain();
                fs.truncate(old, page);
                check(fs.drain().deltas, "lost suffix before collection");
            }
        }
        if (changed)
        {
            logged_session fs(base.members(), "vol", base.logs(), mode::writable);
            fs.unlink("old");
            const auto ino = fs.create("new").ino;
            fs.write(ino, 0, byte_buffer(2 * page, 81));
            fs.rename("new", "saved");
            fs.truncate(ino, page + 17);
            fs.sync();
        }
        const installation control(base, policy::drop_all);
        std::size_t land = SIZE_MAX;
        const auto run = [=, &land](const installation& disk)
        {
            if (detach)
            {
                write_log_fence::detach(disk.members(), "vol", disk.logs());
                return;
            }
            if (task == action::repair)
            {
                const auto report = write_log_fence::repair(disk.members(), "vol", disk.logs());
                check(report.resolved(), "failed bound repair");
                return;
            }
            if (!changed)
            {
                logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
                if (task == action::collect)
                {
                    check(fs.collect(), "no collectible zone");
                }
                else
                {
                    const auto step = fs.drain_step(1, true);
                    check(step.deltas && step.pages == 1 && step.carried == 1, "lost delta split");
                }
                return;
            }
            logged_index_cache cache;
            cache.files = 8;
            if (task == action::fold)
            {
                cache.suffix_pairs = 1;
            }
            std::mutex mutex;
            logged_session fs(disk.members(), "vol", disk.logs(), mode::writable, {}, shora_fs::unix_ns, 0, cache);
            fs.enable_pipeline(mutex, io::backend::inline_only);
            std::unique_lock guard(mutex);
            unsigned slices = 0;
            while (fs.stats().visible != fs.stats().applied)
            {
                const auto turn = fs.background_step(guard, 64, true);
                slices += turn.fold;
                if (turn.fold && slices == 1)
                {
                    // Advance the native generation between the leaves and
                    // their parents. A restart owes the direct bytes too.
                    fs.write(fs.lookup("saved")->ino, 2 * page, byte_buffer(128_KiB, 47));
                    fs.sync();
                    land = disk.rig.metadata.scheduler->events;
                }
                check(turn.remap || turn.fold || turn.edits, "stalled mixed edit");
                if (turn.edits)
                {
                    check(turn.deltas == (task == action::edit), "unexpected delta selection");
                }
            }
            check(task == action::edit ? !slices : slices > 1, "wrong fold slice count");
        };
        run(control);
        const auto end = control.rig.metadata.scheduler->events;
        check(end > 0, "no fold after image release");
        for (std::size_t site = 0; site < end; ++site)
        {
            for (auto fault :
                 {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
            {
                const installation live(base, policy::drop_all);
                auto& scheduler = *live.rig.metadata.scheduler;
                scheduler.plan = fault_plan{site, fault, 513};
                try
                {
                    run(live);
                    check(false, "missed fold cut");
                }
                catch (const power_cut_event&)
                {
                    check(scheduler.events == site + 1, "wrong fold cut");
                }
                for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
                {
                    installation cold(live, how, site + 27);
                    if (detach)
                    {
                        run(cold);
                        auto array = cold.rig.open(false);
                        const shora_fs ordinary(*array, "vol", shora_fs::mode::check);
                        verify(ordinary, count, 1);
                        continue;
                    }
                    if (task == action::repair)
                    {
                        run(cold);
                    }
                    logged_session fs(cold.members(), "vol", cold.logs(), mode::writable);
                    if (changed)
                    {
                        check(!fs.lookup("old") && !fs.lookup("new") && fs.lookup("saved"), "lost namespace edit");
                        const auto ino = fs.lookup("saved")->ino;
                        check(fs.read(ino, 0, page + 17) == byte_buffer(page + 17, 81), "lost clipped data");
                        const auto stream = fs.read(ino, 2 * page, 128_KiB);
                        check(
                            (site < land && stream.empty()) || stream == byte_buffer(128_KiB, 47),
                            "lost direct stream"
                        );
                    }
                    else
                    {
                        const auto data = fs.read(fs.lookup("old")->ino, 0, 2 * page);
                        check(
                            data == (task == action::carry ? byte_buffer(2 * page, 92) : byte_buffer(page, 73)),
                            "lost old file"
                        );
                    }
                    check(
                        write_log::inspect(cold.binding, cold.logs()).selected.floor.lsn == fs.stats().applied,
                        "fold moved log floor"
                    );
                    verify(fs, count, 1);
                    if (how == policy::drop_all && fault == fault_kind::crash_before)
                    {
                        fs.drain();
                        fs.audit();
                    }
                }
            }
        }
        std::cout << end << " fold sites, " << end * 16 << " images\n";
    }
}

void logged_delta_cuts(unsigned layout)
{
    if (!per_request_durability)
    {
        constexpr std::array layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
        grouped_replay(layouts.at(layout));
        install_cuts(layout, shape::grouped);
        if (layouts.at(layout) == raid_layout::raid10)
        {
            install_cuts(layout, shape::continued);
        }
    }
}

void logged_install_cuts(unsigned layout)
{
    if (!per_request_durability)
    {
        install_cuts(layout, shape::slices);
        install_cuts(layout, shape::fragmented);
        install_cuts(layout, shape::moved);
        install_cuts(layout, shape::singletons);
    }
}
} // namespace tau::shora::test
