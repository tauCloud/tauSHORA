// RFC 0023 S1-11: ranked locks (R5), completions delivered to their submitter, the band order of the
// simulated queues, and F8 (synchronous member I/O): concurrent writers, a reset racing reads and
// writes, and FLUSHers with a latency watchdog on a threaded array over seeded simulated queues, with a
// consistent power cut taken while they run.
#include <tau/shora/base/ranked_mutex.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>

namespace tau::shora::test
{
namespace
{
std::atomic<unsigned> rank_violations{0};

void count_violation(lock_rank, lock_rank) noexcept
{
    ++rank_violations;
}
} // namespace

void lock_rank_tests()
{
    const auto previous = set_lock_rank_handler(&count_violation);
    rank_violations = 0;
    // The checker alone, on lock addresses that are never locked: a real inversion would also trip
    // ThreadSanitizer's own lock-order detector.
    const int l4 = 0;
    const int l5 = 0;
    const int l6 = 0;
    auto acquire = [](lock_rank rank, const int& lock) { detail::rank_acquire(rank, &lock); };
    auto release = [](const int& lock) { detail::rank_release(&lock); };
    acquire(lock_rank::array_state, l4);
    acquire(lock_rank::zone, l5);
    acquire(lock_rank::bands, l6);
    release(l6);
    release(l5);
    release(l4);
    check(rank_violations == 0, "ascending ranks are accepted");
    acquire(lock_rank::bands, l6);
    acquire(lock_rank::zone, l5);
    release(l5);
    release(l6);
    check(rank_violations == 1, "a lower rank after a higher one is a violation");
    acquire(lock_rank::zone, l5);
    release(l5);
    acquire(lock_rank::array_state, l4);
    acquire(lock_rank::zone, l5);
    release(l4); // out of order, as a condition wait or an early unlock does
    release(l5);
    check(rank_violations == 1, "a released lock no longer counts");
    acquire(lock_rank::array_state, l4);
    acquire(lock_rank::array_state, l5);
    release(l5);
    release(l4);
    check(rank_violations == 2, "a rank is not reentrant");
    acquire(lock_rank::zone, l5);
    {
        const lock_rank_suspension nested;
        acquire(lock_rank::array_state, l4);
        release(l4);
    }
    check(rank_violations == 2, "a suspension skips the check");
    acquire(lock_rank::array_state, l4);
    release(l4);
    release(l5);
    check(rank_violations == 3, "the suspension ended with its scope");
    set_lock_rank_handler(previous);
    ranked_shared_mutex state(lock_rank::array_state);

    // Writer preference: once a writer waits, a new reader waits behind it.
    std::atomic<int> order{0};
    int writer_at = 0;
    int reader_at = 0;
    state.lock_shared();
    std::thread writer(
        [&]
        {
            const std::scoped_lock l4(state);
            writer_at = ++order;
        }
    );
    // Give the writer time to queue behind the reader.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::thread reader(
        [&]
        {
            const std::shared_lock l4(state);
            reader_at = ++order;
        }
    );
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    state.unlock_shared();
    writer.join();
    reader.join();
    check(writer_at == 1 && reader_at == 2, "a waiting writer goes before later readers");
}

namespace
{
struct delivery
{
    std::atomic<std::size_t> done{0};
    std::atomic<bool> wrong_thread{false};
    std::thread::id owner;

    static void complete(io::request& r) noexcept
    {
        auto& d = *static_cast<delivery*>(r.context);
        if (std::this_thread::get_id() != d.owner)
        {
            d.wrong_thread = true;
        }
        ++d.done;
    }
};
} // namespace

// Several threads submit to one queue and each reaps it: every completion runs on its submitter's
// thread, whatever the backend, and every thread gets all of its own (S1-11).
void io_submitter_delivery()
{
    for (auto kind : {io::backend::inline_only, io::backend::threads, io::backend::simulated})
    {
        auto scheduler = std::make_shared<simulation_scheduler>();
        auto device = std::make_shared<memory_device>(std::make_shared<media_image>("shared", 1_MiB), scheduler);
        io::engine engine(kind, 7);
        auto& q = engine.queue_for(device);
        constexpr int threads = 4;
        constexpr int per_thread = 64;
        std::vector<delivery> tallies(threads);
        std::vector<std::thread> workers;
        workers.reserve(threads);
        std::atomic<bool> stalled{false};
        for (int t = 0; t < threads; ++t)
        {
            workers.emplace_back(
                [&, t]
                {
                    auto& tally = tallies[t];
                    tally.owner = std::this_thread::get_id();
                    std::vector<io::request> requests(per_thread);
                    std::vector<std::uint8_t> bytes(512, static_cast<std::uint8_t>(t));
                    for (int i = 0; i < per_thread; ++i)
                    {
                        auto& r = requests[i];
                        r.op = i % 8 == 7 ? io::opcode::flush : io::opcode::write;
                        r.offset = static_cast<std::uint64_t>(t * per_thread + i) * 512;
                        r.data = r.op == io::opcode::write ? std::span(bytes) : std::span<std::uint8_t>{};
                        r.done = &delivery::complete;
                        r.context = &tally;
                        q.submit(r);
                    }
                    for (int spins = 0; tally.done < per_thread; ++spins)
                    {
                        if (spins > 100000)
                        {
                            stalled = true;
                            return;
                        }
                        q.reap(true);
                    }
                }
            );
        }
        for (auto& w : workers)
        {
            w.join();
        }
        check(!stalled, "every submitter reaps all of its completions");
        for (const auto& tally : tallies)
        {
            check(tally.done == per_thread && !tally.wrong_thread, "completions run on the submitting thread");
        }
    }

    // Writes and zone operations of one zone keep their submission order on a simulated queue; other
    // zones and devices are reordered freely.
    bool reordered = false;
    for (std::uint64_t seed = 0; seed < 32; ++seed)
    {
        auto scheduler = std::make_shared<simulation_scheduler>();
        auto media = std::make_shared<zoned_media_image>("zoned", physical_geometry{512, 32, 32, 0, 0}, 4);
        auto device = std::make_shared<memory_zoned_device>(media, scheduler);
        io::engine engine(io::backend::simulated, seed);
        io::batch batch(engine);
        auto& q = engine.queue_for(device);
        std::vector<std::uint8_t> bytes(512, 1);
        batch.add_write(q, 0, bytes, false);           // zone 0
        batch.add_write(q, 32ULL * 512, bytes, false); // zone 1
        batch.add_write(q, 512, bytes, false);         // zone 0, after the first
        batch.add(q, io::opcode::zone_finish, 0);      // zone 0, after both writes
        batch.add(q, io::opcode::zone_reset, 1);       // zone 1, after its write
        batch.run();                                   // a write behind the finish of its zone would fail
        const auto trace = engine.trace();
        std::vector<std::uint64_t> completed;
        for (const auto& e : trace)
        {
            if (e.completion)
            {
                completed.push_back(
                    e.op == io::opcode::write ? e.offset / (32ULL * 512) * 10 + e.offset % (32ULL * 512) / 512
                                              : 100 + e.offset
                );
            }
        }
        auto at = [&](std::uint64_t key) { return std::ranges::find(completed, key) - completed.begin(); };
        check(at(0) < at(1) && at(1) < at(100) && at(10) < at(101), "one zone keeps its submission order");
        reordered = reordered || at(10) < at(0) || at(101) < at(100);
    }
    check(reordered, "different zones are still reordered");
}

namespace
{
// The byte a writer puts at offset `i` of zone `zone` in generation `generation`.
std::uint8_t pattern(std::uint32_t zone, std::uint64_t generation, std::uint64_t i)
{
    return static_cast<std::uint8_t>(std::uint64_t{zone} * 131 + generation * 17 + i * 7 + (i >> 9) + 1);
}

byte_buffer pattern_bytes(std::uint32_t zone, std::uint64_t generation, std::uint64_t from, std::size_t length)
{
    byte_buffer out(length);
    for (std::size_t i = 0; i < length; ++i)
    {
        out[i] = pattern(zone, generation, from + i);
    }
    return out;
}

// One zone's writer: appends pattern bytes and publishes what completed and what a FLUSH covers.
struct zone_oracle
{
    std::atomic<std::uint64_t> generation{0};
    std::atomic<std::uint64_t> admitted{0}; // bytes submitted in this generation, completed or not
    std::atomic<std::uint64_t> written{0};  // bytes completed in this generation
    std::atomic<std::uint64_t> flushed{0};  // bytes a completed FLUSH (or FUA write) made durable
};

struct f8_failure
{
    std::mutex mutex;
    std::string message;

    void record(const std::string& what)
    {
        const std::scoped_lock lock(mutex);
        if (message.empty())
        {
            message = what;
        }
    }

    bool failed()
    {
        const std::scoped_lock lock(mutex);
        return !message.empty();
    }
};

// Checks one recovered zone: generation `generation`, a write pointer at least `floor` and at most
// `ceiling` bytes, holding the writer's pattern below it.
bool recovered_prefix(
    const stripe_array& array,
    std::uint32_t zone,
    std::uint64_t generation,
    std::uint64_t floor,
    std::uint64_t ceiling
)
{
    const auto report = array.report_zones()[zone];
    const auto wp = (report.wp - report.start) * 512;
    if (report.generation != generation || wp < floor || wp > ceiling)
    {
        return false;
    }
    for (std::uint64_t at = 0; at < wp; at += 64_KiB)
    {
        const auto length = std::min<std::uint64_t>(64_KiB, wp - at);
        if (array.read(report.start + at / 512, static_cast<std::uint32_t>(length / 512))
            != pattern_bytes(zone, generation, at, length))
        {
            return false;
        }
    }
    return true;
}

// A data member that checks B1 at every physical reset of member 0's bands (one member suffices: a
// reclaim resets a band on every member under one claim): the band must not be owned in the durable
// state, assembled read-only from the rig's durable images at that moment (durable_bands).
class audited_device final : public zoned_device
{
public:
    audited_device(std::shared_ptr<zoned_device> inner, const native_rig& rig, bool audit, f8_failure& failure)
        : inner_(std::move(inner))
        , rig_(rig)
        , audit_(audit)
        , failure_(failure)
    {
    }

    const std::string& identity() const override
    {
        return inner_->identity();
    }

    std::uint64_t size() const override
    {
        return inner_->size();
    }

    const physical_geometry& geometry() const override
    {
        return inner_->geometry();
    }

    std::vector<physical_zone> report_zones() const override
    {
        return inner_->report_zones();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return inner_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        inner_->write(offset, bytes);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        inner_->write_fua(offset, bytes);
    }

    void flush() override
    {
        inner_->flush();
    }

    void manage_zone(std::uint32_t zone, zone_op operation) override
    {
        if (audit_ && operation == zone_op::reset)
        {
            ++resets;
            for (const auto owner : durable_bands(rig_))
            {
                if (owner == zone)
                {
                    failure_.record("B1: a durably owned band was reset");
                }
            }
        }
        inner_->manage_zone(zone, operation);
    }

    static inline std::atomic<std::uint64_t> resets{0};

private:
    std::shared_ptr<zoned_device> inner_;
    const native_rig& rig_;
    bool audit_;
    f8_failure& failure_;
};

// A power cut taken while the threads run, with what each zone must and may hold.
struct f8_cut
{
    std::unique_ptr<native_rig> rig;
    std::vector<std::uint64_t> floors, ceilings;
    std::uint64_t racer_before = 0, racer_after = 0; // the racer's generation around the cut
};

stripe_concurrency_stats f8_run(raid_config config, std::uint64_t seed, std::chrono::milliseconds duration)
{
    // Unlimited device zone limits, so seven threads never hit the logical open and active caps.
    const physical_geometry geometry{512, 4096, 4096, 0, 0};
    constexpr std::uint32_t logical = 6;
    constexpr std::uint32_t writers = 4;
    constexpr std::uint32_t racer = 4; // the zone a reset races reads and writes on
    native_rig rig(config);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        rig.media[i] = std::make_shared<zoned_media_image>("disk-" + std::to_string(i), geometry, logical + 3);
    }
    rig.restart();
    f8_failure failure;
    std::vector<std::shared_ptr<zoned_device>> devices;
    devices.reserve(config.members);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        devices.push_back(std::make_shared<audited_device>(rig.devices[i], rig, i == 0, failure));
    }
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::simulated, seed);
    options.threads = 1;
    options.commit_soft_bytes = 8_KiB; // spontaneous commits too, beside the FLUSHes
    auto array = std::make_unique<stripe_array>(rig.metadata.create(), devices, logical, 1024, false, options);
    const auto capacity = array->report_zones()[0].capacity * 512;
    std::vector<std::uint64_t> starts;
    for (const auto& report : array->report_zones())
    {
        starts.push_back(report.start);
    }

    std::vector<zone_oracle> oracle(logical);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> flushes{0};
    std::atomic<std::int64_t> slowest{0}; // microseconds
    std::mutex racer_mutex;               // the racer's generation and its flushed floor change together
    std::vector<std::thread> threads;
    threads.reserve(writers + 3);

    auto guarded = [&](auto body)
    {
        return [&, body]
        {
            try
            {
                body();
            }
            catch (const std::exception& e)
            {
                failure.record(e.what());
                stop = true;
            }
        };
    };
    // Appenders, one per zone. A FUA append makes everything before it durable too.
    for (std::uint32_t zone = 0; zone < writers; ++zone)
    {
        threads.emplace_back(guarded(
            [&, zone]
            {
                std::mt19937_64 random(seed * 97 + zone);
                auto& o = oracle[zone];
                while (!stop && !failure.failed())
                {
                    const auto at = o.written.load();
                    const auto length = std::min<std::uint64_t>(512 * (1 + random() % 12), capacity - at);
                    if (length == 0)
                    {
                        break;
                    }
                    const bool fua = random() % 16 == 0;
                    o.admitted = at + length;
                    array->append(zone, pattern_bytes(zone, 0, at, length), fua);
                    o.written = at + length;
                    if (fua)
                    {
                        o.flushed = at + length;
                    }
                }
            }
        ));
    }
    // The racer: appends to its zone and resets it now and then; readers race both.
    threads.emplace_back(guarded(
        [&]
        {
            std::mt19937_64 random(seed * 97 + racer);
            auto& o = oracle[racer];
            while (!stop && !failure.failed())
            {
                const auto at = o.written.load();
                if (random() % 24 == 0 || at + 6_KiB > capacity)
                {
                    array->manage(racer, zone_op::reset);
                    // Durable on completion (2.2).
                    const std::scoped_lock lock(racer_mutex);
                    o.written = 0;
                    o.flushed = 0;
                    o.admitted = 0;
                    ++o.generation;
                    continue;
                }
                const auto length = 512 * (1 + random() % 12);
                o.admitted = at + length;
                array->append(racer, pattern_bytes(racer, o.generation, at, length));
                o.written = at + length;
            }
        }
    ));
    // A reader checking completed bytes of every zone, the racer's above all. A read racing a reset
    // returns the old generation's bytes, the new one's, or zeros past the write pointer (6.2).
    threads.emplace_back(guarded(
        [&]
        {
            std::mt19937_64 random(seed * 97 + 77);
            while (!stop && !failure.failed())
            {
                const auto zone = random() % 2 ? racer : static_cast<std::uint32_t>(random() % writers);
                const auto generation = oracle[zone].generation.load();
                const auto length = oracle[zone].written.load() / 512 * 512;
                if (length == 0)
                {
                    continue;
                }
                const auto from = random() % (length / 512) * 512;
                const auto count = std::min<std::uint64_t>(length - from, 16_KiB);
                const auto bytes = array->read(starts[zone] + from / 512, static_cast<std::uint32_t>(count / 512));
                const auto later = oracle[zone].generation.load();
                for (std::size_t i = 0; i < bytes.size(); ++i)
                {
                    bool ok = bytes[i] == 0 && zone == racer;
                    for (auto g = generation; !ok && g <= later; ++g)
                    {
                        ok = bytes[i] == pattern(zone, g, from + i);
                    }
                    if (!ok)
                    {
                        throw std::runtime_error("a concurrent read returned bytes no write produced");
                    }
                }
            }
        }
    ));
    // A FLUSHer with a latency watchdog (N1): every FLUSH ends within a bound.
    threads.emplace_back(guarded(
        [&]
        {
            while (!stop && !failure.failed())
            {
                std::vector<std::uint64_t> covered(logical);
                for (std::uint32_t zone = 0; zone < logical; ++zone)
                {
                    covered[zone] = oracle[zone].written;
                }
                const auto generation = oracle[racer].generation.load();
                const auto begin = std::chrono::steady_clock::now();
                array->flush();
                const auto took =
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
                        .count();
                slowest = std::max<std::int64_t>(slowest, took);
                if (took > 10'000'000)
                {
                    throw std::runtime_error("a FLUSH took longer than the watchdog allows");
                }
                ++flushes;
                const std::scoped_lock lock(racer_mutex);
                for (std::uint32_t zone = 0; zone < logical; ++zone)
                {
                    if (zone != racer || oracle[racer].generation == generation)
                    {
                        auto& f = oracle[zone].flushed;
                        for (auto seen = f.load();
                             seen < covered[zone] && !f.compare_exchange_weak(seen, covered[zone]);)
                        {
                        }
                    }
                }
            }
        }
    ));

    // Consistent power cuts while everything runs: the durable floors are read first, then every
    // device's image is taken under the simulator's lock, then the ceilings.
    std::vector<f8_cut> cuts;
    for (int c = 0; c < 2; ++c)
    {
        std::this_thread::sleep_for(duration / 3);
        auto& cut = cuts.emplace_back();
        cut.racer_before = oracle[racer].generation;
        for (std::uint32_t zone = 0; zone < logical; ++zone)
        {
            cut.floors.push_back(oracle[zone].flushed);
        }
        {
            const std::scoped_lock frozen(rig.metadata.scheduler->mutex);
            cut.rig = std::make_unique<native_rig>(rig.fork(power_cut_policy::random_subset, seed * 10 + c));
        }
        // Anything the cut can hold was submitted before it.
        for (std::uint32_t zone = 0; zone < logical; ++zone)
        {
            cut.ceilings.push_back(oracle[zone].admitted);
        }
        cut.racer_after = oracle[racer].generation;
    }
    const auto deadline = std::chrono::steady_clock::now() + duration / 3;
    while (!stop && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop = true;
    for (auto& t : threads)
    {
        t.join();
    }
    check(!failure.failed(), failure.message.c_str());
    check(flushes > 0, "the FLUSHer completed FLUSHes");
    const auto stats = array->concurrency_stats();
    std::cout << "  F8 " << config.members << " members seed " << seed << ": " << stats.admissions << " admissions, "
              << stats.overlapped << " overlapped a commit, " << stats.captures << " captures, " << stats.thread_commits
              << " commit-thread rounds, " << flushes << " FLUSHes (slowest " << slowest / 1000 << " ms), "
              << audited_device::resets.exchange(0) << " audited resets\n";

    // The mid-run cuts: every appender zone holds a prefix of what it wrote, at least what a FLUSH made
    // durable before the cut. A reset is durable on completion, so the racer recovers a generation no
    // older than the one before the cut, and no newer than a reset in flight then; when no reset ran
    // across the cut, its zone holds the same prefix as the others.
    for (const auto& cut : cuts)
    {
        auto store = checkpoint_store::assemble(cut.rig->metadata.devices, false);
        const stripe_array recovered(std::move(store), cut.rig->devices);
        for (std::uint32_t zone = 0; zone < writers; ++zone)
        {
            check(
                recovered_prefix(recovered, zone, 0, cut.floors[zone], cut.ceilings[zone]),
                "a zone recovers a prefix of its writes, with every flushed byte"
            );
        }
        const auto generation = recovered.report_zones()[racer].generation;
        check(
            generation >= cut.racer_before && generation <= cut.racer_after + 1,
            "a completed reset survives the cut"
        );
        if (cut.racer_before == cut.racer_after && generation == cut.racer_before)
        {
            check(
                recovered_prefix(recovered, racer, generation, cut.floors[racer], cut.ceilings[racer]),
                "the racer recovers a prefix of its writes, with every flushed byte"
            );
        }
        else
        {
            check(recovered_prefix(recovered, racer, generation, 0, capacity), "the racer recovers its own bytes");
        }
    }
    // A clean end: FLUSH, then a power cut that drops every volatile cache.
    array->flush();
    for (std::uint32_t zone = 0; zone <= racer; ++zone)
    {
        oracle[zone].flushed = oracle[zone].written.load();
    }
    auto crashed = rig.fork(power_cut_policy::drop_all);
    array.reset();
    auto store = checkpoint_store::assemble(crashed.metadata.devices, false);
    const stripe_array recovered(std::move(store), crashed.devices);
    for (std::uint32_t zone = 0; zone <= racer; ++zone)
    {
        const auto& o = oracle[zone];
        check(
            recovered_prefix(recovered, zone, o.generation, o.written, o.written),
            "every write completed before the last FLUSH survives"
        );
    }
    return stats;
}
} // namespace

void native_concurrency(unsigned layout)
{
    const std::vector<raid_config> configs{{raid_layout::raid5, 4}, {raid_layout::stripe, 4}, {raid_layout::raid6, 5}};
    const auto config = configs.at(layout);
    std::uint64_t overlapped = 0;
    for (std::uint64_t seed = 1; seed <= 3; ++seed)
    {
        overlapped += f8_run(config, seed + layout * 10ULL, std::chrono::milliseconds(300)).overlapped;
    }
    // Acceptance (S1-11): capture and commit overlap foreground admissions.
    check(overlapped > 0, "foreground admissions overlap commits");
}

namespace
{
// A test-held point of one thread: `reach` reports the stage reached, `release` lets it go on.
struct gate
{
    std::mutex m;
    std::condition_variable cv;
    int stage = 0;

    void set(int s)
    {
        {
            const std::scoped_lock lock(m);
            stage = s;
        }
        cv.notify_all();
    }

    bool wait_for(int s, std::chrono::milliseconds limit = std::chrono::milliseconds(10000))
    {
        std::unique_lock lock(m);
        return cv.wait_for(lock, limit, [&] { return stage >= s; });
    }
};

// A RAID5x3 array over unlimited zones whose test hook forwards to `hook`.
struct hooked_array
{
    native_rig rig{{raid_layout::raid5, 3}};
    std::shared_ptr<std::function<bool(const char*, std::uint64_t)>> hook =
        std::make_shared<std::function<bool(const char*, std::uint64_t)>>();
    std::unique_ptr<stripe_array> array;

    explicit hooked_array(array_options options = {})
    {
        for (std::uint32_t i = 0; i < 3; ++i)
        {
            rig.media[i] = std::make_shared<zoned_media_image>(
                "disk-" + std::to_string(i),
                physical_geometry{512, 4096, 4096, 0, 0},
                6
            );
        }
        rig.restart();
        options.test_hook = [h = hook](const char* point, std::uint64_t value) { return *h && (*h)(point, value); };
        array = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, 3, 1024, false, std::move(options));
    }

    std::uint64_t start(std::uint32_t zone) const
    {
        return array->report_zones()[zone].start;
    }

    // What a power cut of every cache leaves, assembled read-only.
    std::unique_ptr<stripe_array> crashed(std::unique_ptr<native_rig>& keep) const
    {
        {
            const std::scoped_lock frozen(rig.metadata.scheduler->mutex);
            keep = std::make_unique<native_rig>(rig.fork(power_cut_policy::drop_all));
        }
        return std::make_unique<stripe_array>(checkpoint_store::assemble(keep->metadata.devices, false), keep->devices);
    }
};
} // namespace

// Deterministic interleavings of the lock split (S1-11 review), each held at an array_options::test_hook
// point that no engine or device lock covers.
void native_concurrency_interleavings()
{
    // B1 and the reclaim claim: a reclaim holds its claim on a released band across the reset of every
    // member, so a concurrent first-band allocation takes another band, and the next one that takes
    // this band finds it empty on every member.
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.flush();
        const auto band = a.zone_bands()[0];
        gate g;
        std::thread::id resetter;
        std::mutex id_mutex;
        *h.hook = [&](const char* point, std::uint64_t value)
        {
            std::unique_lock lock(id_mutex);
            if (std::string_view(point) == "reclaim.claimed" && value == band && std::this_thread::get_id() == resetter
                && g.stage == 0)
            {
                lock.unlock();
                g.set(1);
                g.wait_for(2);
            }
            return false;
        };
        std::thread r(
            [&]
            {
                {
                    const std::scoped_lock lock(id_mutex);
                    resetter = std::this_thread::get_id();
                }
                a.manage(0, zone_op::reset);
            }
        );
        check(g.wait_for(1), "the reset's reclaim holds its claim on the released band");
        a.append(1, byte_buffer(stripe, 2)); // a first band while the claim is held
        const auto other = a.zone_bands()[1];
        g.set(2);
        r.join();
        *h.hook = nullptr;
        check(other != band, "a band being reclaimed is never allocated");
        a.append(2, byte_buffer(stripe, 3)); // takes the reclaimed band, empty on every member
        check(a.zone_bands()[2] == band, "the reclaimed band is allocated again");
        a.flush();
        std::unique_ptr<native_rig> keep;
        auto recovered = h.crashed(keep);
        check(
            recovered->read(h.start(1), static_cast<std::uint32_t>(stripe / 512)) == byte_buffer(stripe, 2)
                && recovered->read(h.start(2), static_cast<std::uint32_t>(stripe / 512)) == byte_buffer(stripe, 3),
            "both new bands hold their writes"
        );
    }
    // A capture superseded by a checkpoint (the transaction does not fit) hands its band owners back:
    // a band the transaction released is reclaimed once the checkpoint is durable (restore).
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.flush();
        const auto band = a.zone_bands()[0];
        int forced = 0;
        *h.hook = [&](const char* point, std::uint64_t)
        {
            const bool fits = std::string_view(point) == "commit.fits";
            forced += fits ? 1 : 0;
            return fits;
        };
        a.manage(0, zone_op::reset);
        *h.hook = nullptr;
        check(forced == 1, "the reset's transaction was superseded by a checkpoint");
        for (const auto& d : h.rig.devices)
        {
            const auto physical = d->report_zone(band);
            check(physical.wp == 0 && physical.state == zone_state::empty, "the released band is reclaimed");
        }
    }
    // The physical finish of a full zone rechecks, with the band pinned, that the zone still holds it
    // full in the same generation: a reset and a new first band (the same band again) in between are
    // never finished under the new write.
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.manage(0, zone_op::finish);
        const auto band = a.zone_bands()[0];
        gate g;
        std::thread::id finisher;
        std::mutex id_mutex;
        *h.hook = [&](const char* point, std::uint64_t value)
        {
            std::unique_lock lock(id_mutex);
            if (std::string_view(point) == "reclaim.finishing" && value == band
                && std::this_thread::get_id() == finisher && g.stage == 0)
            {
                lock.unlock();
                g.set(1);
                g.wait_for(2);
            }
            return false;
        };
        std::thread f(
            [&]
            {
                {
                    const std::scoped_lock lock(id_mutex);
                    finisher = std::this_thread::get_id();
                }
                a.manage(1, zone_op::close); // its reclaim reads zone 0 as full on `band`
            }
        );
        check(g.wait_for(1), "a reclaim is about to finish zone 0's band");
        a.manage(0, zone_op::reset);
        a.append(0, byte_buffer(stripe, 2)); // the lowest free band again
        check(a.zone_bands()[0] == band, "the reset zone takes the same band again");
        g.set(2);
        f.join();
        *h.hook = nullptr;
        for (const auto& d : h.rig.devices)
        {
            check(d->report_zone(band).state != zone_state::full, "a reused band is never finished");
        }
        a.append(0, byte_buffer(stripe, 3));
        a.flush();
        std::unique_ptr<native_rig> keep;
        check(
            h.crashed(keep)->read(h.start(0), static_cast<std::uint32_t>(2 * stripe / 512)) ==
                [&]
                {
                    byte_buffer both(stripe, 2);
                    both.insert(both.end(), stripe, 3);
                    return both;
                }(),
            "the zone keeps both writes"
        );
    }
    if constexpr (per_request_durability)
    {
        return; // every write commits on completion: no FLUSH ever finds anything to hold
    }
    // A FLUSH during a commit returns only once that commit is durable (coverage): it waits for the
    // commit lock, never for a durable_seq advanced early.
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.flush();
        a.append(0, byte_buffer(stripe, 5));
        gate g;
        *h.hook = [&](const char* point, std::uint64_t)
        {
            if (std::string_view(point) == "barrier.flushed" && g.stage == 0)
            {
                g.set(1);
                g.wait_for(2);
            }
            return false;
        };
        std::thread first([&] { a.flush(); });
        check(g.wait_for(1), "the first FLUSH is between its barrier and its FUA writes");
        std::atomic<bool> returned{false};
        std::thread second(
            [&]
            {
                a.flush();
                returned = true;
            }
        );
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const bool early = returned;
        g.set(2);
        first.join();
        second.join();
        *h.hook = nullptr;
        check(!early, "a FLUSH never returns before the commit covering it is durable");
        std::unique_ptr<native_rig> keep;
        check(
            h.crashed(keep)->read(h.start(0) + stripe / 512, static_cast<std::uint32_t>(stripe / 512))
                == byte_buffer(stripe, 5),
            "the flushed write survives"
        );
    }
    // J1: a write that completes after a barrier took its marks is flushed by the next barrier. The
    // window is held after the barrier's batch returns, so this catches marks cleared after that point;
    // a clear placed inside the batch, right after its flushes complete, would need a hook in io::batch.
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.append(1, byte_buffer(stripe, 2));
        a.flush();
        a.append(0, byte_buffer(stripe, 3));
        gate g;
        *h.hook = [&](const char* point, std::uint64_t)
        {
            if (std::string_view(point) == "barrier.flushed" && g.stage == 0)
            {
                g.set(1);
                g.wait_for(2);
            }
            return false;
        };
        std::thread first([&] { a.flush(); });
        check(g.wait_for(1), "the FLUSH has flushed and not yet written its group");
        a.append(1, byte_buffer(stripe, 4)); // completes inside that window
        g.set(2);
        first.join();
        *h.hook = nullptr;
        a.flush();
        std::unique_ptr<native_rig> keep;
        check(
            h.crashed(keep)->read(h.start(1) + stripe / 512, static_cast<std::uint32_t>(stripe / 512))
                == byte_buffer(stripe, 4),
            "a late write is flushed before the group that references it"
        );
    }
    // Threaded mode: a commit that fails on the commit thread wakes the FLUSH waiting for it with
    // errc::io (no lost wakeup), repeatedly.
    for (int round = 0; round < 20; ++round)
    {
        array_options options;
        options.threads = 1;
        hooked_array h(options);
        h.array->append(0, byte_buffer(512, 9));
        {
            const std::scoped_lock lock(h.rig.metadata.scheduler->mutex);
            h.rig.metadata.scheduler->plan = fault_plan{h.rig.metadata.scheduler->events, fault_kind::io_error};
        }
        auto flushed = std::async(
            std::launch::async,
            [&]
            {
                try
                {
                    h.array->flush();
                }
                catch (const error& e)
                {
                    return e.code;
                }
                return errc::invalid;
            }
        );
        check(
            flushed.wait_for(std::chrono::seconds(10)) == std::future_status::ready,
            "a FLUSH waiting on a failed commit returns"
        );
        check(flushed.get() == errc::io, "it fails with EIO");
    }
    // Threaded mode: the commit timer starts again for the completions a commit did not capture, so a
    // steady writer gets one commit per interval, not two.
    {
        array_options options;
        options.threads = 1;
        options.commit_interval = std::chrono::milliseconds(40);
        options.commit_soft_bytes = 1_GiB;
        hooked_array h(options);
        *h.hook = [&](const char* point, std::uint64_t)
        {
            if (std::string_view(point) == "barrier.flushed")
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10)); // a commit long enough to overlap
            }
            return false;
        };
        const auto duration = std::chrono::milliseconds(1000);
        const auto end = std::chrono::steady_clock::now() + duration;
        std::uint64_t at = 0;
        while (std::chrono::steady_clock::now() < end)
        {
            h.array->append(0, byte_buffer(512, static_cast<std::uint8_t>(at)));
            at += 512;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const auto rounds = h.array->concurrency_stats().thread_commits;
        h.array.reset();
        std::cout << "  " << rounds << " commit rounds in " << duration.count() << " ms at a "
                  << options.commit_interval.count() << " ms interval\n";
        check(
            rounds > 0 && rounds <= static_cast<std::uint64_t>(duration / options.commit_interval) + 2,
            "one commit per interval"
        );
    }
}
} // namespace tau::shora::test
