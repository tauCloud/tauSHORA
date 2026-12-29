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
#include <deque>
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

stripe_concurrency_stats f8_run(
    raid_config config,
    std::uint64_t seed,
    std::chrono::milliseconds duration,
    bool sequential = false
)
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
    threads.reserve(writers + 4);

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
    // Pipelined appenders (S1-12a), through views of the whole array with up to four appends in flight
    // each: one per zone, and a second one on zone 0, so one zone's writes are installed by either thread.
    // Appends complete in zone order, so a completed one covers every earlier one of its zone; a FUA
    // append makes everything before it durable too.
    std::mutex shared_zone; // zone 0's two appenders: an offset is reserved and admitted together
    auto raise = [](std::atomic<std::uint64_t>& value, std::uint64_t to)
    {
        for (auto seen = value.load(); seen < to && !value.compare_exchange_weak(seen, to);)
        {
        }
    };
    for (std::uint32_t appender = 0; appender <= writers; ++appender)
    {
        const auto zone = appender % writers;
        threads.emplace_back(guarded(
            [&, appender, zone]
            {
                std::mt19937_64 random(seed * 97 + appender);
                auto& o = oracle[zone];
                struct in_flight
                {
                    volume_request request;
                    byte_buffer bytes;
                    std::uint64_t end = 0;
                };
                std::deque<in_flight> flight; // outlives the view, which completes it when unwound
                auto view = array->open_view();
                auto retire = [&]
                {
                    auto& oldest = flight.front();
                    while (!oldest.request.completed)
                    {
                        view->poll(true);
                    }
                    if (!oldest.request.result)
                    {
                        throw std::runtime_error("a pipelined append failed");
                    }
                    if (oldest.request.result_lba * 512 + oldest.bytes.size() != starts[zone] * 512 + oldest.end)
                    {
                        throw std::runtime_error("a pipelined append went to the wrong place");
                    }
                    raise(o.written, oldest.end);
                    if (oldest.request.fua)
                    {
                        raise(o.flushed, oldest.end);
                    }
                    flight.pop_front();
                };
                while (!stop && !failure.failed())
                {
                    if (flight.size() >= 1 + random() % 4)
                    {
                        retire();
                        continue;
                    }
                    std::unique_lock lock(shared_zone, std::defer_lock);
                    if (zone == 0)
                    {
                        lock.lock();
                    }
                    const auto at = o.admitted.load();
                    const auto length = std::min<std::uint64_t>(512 * (1 + random() % 12), capacity - at);
                    if (length == 0)
                    {
                        break;
                    }
                    auto& next = flight.emplace_back();
                    next.bytes = pattern_bytes(zone, 0, at, length);
                    next.end = at + length;
                    next.request.op = volume_op::append;
                    next.request.lba = starts[zone];
                    next.request.fua = random() % 16 == 0;
                    next.request.data = next.bytes;
                    o.admitted = next.end;
                    view->submit(next.request);
                }
                while (!flight.empty())
                {
                    retire();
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
    auto read_checked = [&](std::uint32_t zone, std::uint64_t generation, std::uint64_t from, std::uint64_t count)
    {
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
    };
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
                read_checked(zone, generation, from, std::min<std::uint64_t>(length - from, 16_KiB));
            }
        }
    ));
    // S1-15: sequential readers, so read-ahead and the stripe cache race the appends, the FLUSHes and the
    // racer's resets; one follows an appender's zone, one the racer's.
    for (std::uint32_t reader = 0; sequential && reader < 2; ++reader)
    {
        threads.emplace_back(guarded(
            [&, reader]
            {
                const auto zone = reader == 0 ? 1U : racer;
                while (!stop && !failure.failed())
                {
                    const auto generation = oracle[zone].generation.load();
                    const auto length = oracle[zone].written.load() / 512 * 512;
                    for (std::uint64_t from = 0; from + 4_KiB <= length && !stop; from += 4_KiB)
                    {
                        read_checked(zone, generation, from, 4_KiB);
                    }
                }
            }
        ));
    }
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
              << audited_device::resets.exchange(0) << " audited resets, " << stats.staged << " staged, "
              << stats.batches << " batches, FLUSH rounds at most " << stats.flush_rounds << " (per zone "
              << stats.flush_zone_rounds << ")\n";
    // N1: a sustained writer never holds a FLUSH up for more than two rounds of any zone.
    check(per_request_durability || stats.staged > 0, "F8 appends complete into staging");
    check(stats.flush_zone_rounds <= 2, "no FLUSH takes more than two rounds for a zone");
    if (sequential)
    {
        const auto reads = array->read_stats();
        std::cout << "  F8 reads: " << reads.member_reads << " member reads, " << reads.cache_hits << " cache hits, "
                  << reads.prefetched << " shards read ahead, " << reads.degraded << " decoded, " << reads.retries
                  << " retried\n";
        check(reads.prefetched > 0 && reads.cache_hits > 0, "sequential readers read ahead under load");
        check(reads.degraded == 0, "no read decodes an intact stripe");
    }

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

// Reproduce both orders at the admission boundary without other appenders or a staging timer.
// In the second order a concurrent FLUSH completes before the replacement samples any counters.
void native_replacement_drain()
{
    if constexpr (per_request_durability)
    {
        return;
    }
    native_rig source({raid_layout::raid5, 4});
    {
        stripe_array created(source.metadata.create(), source.devices, 2, 1024);
        created.close();
    }
    for (bool flush_first : {false, true})
    {
        native_replacement_rig rig(source);
        std::uint64_t length = 0;
        {
            stripe_array array(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
            length = 2 * array.stripe_bytes() + 512;
            const auto initial = array.concurrency_stats();
            (void)array.append(0, pattern_bytes(0, 0, 0, length));
            const auto staged = array.concurrency_stats();
            check(
                staged.staged == initial.staged + 1 && staged.batches == initial.batches,
                "the test batch is still staged"
            );
            if (flush_first)
            {
                std::async(std::launch::async, [&] { array.flush(); }).get();
            }
            check(
                array.concurrency_stats().batches == initial.batches + (flush_first ? 1 : 0),
                "only the earlier FLUSH can have drained the batch"
            );
            array.begin_replacement(rig.replacements);
            check(
                array.concurrency_stats().batches == initial.batches + 1,
                "replacement drains a pending batch exactly once and never resubmits a flushed one"
            );
            // Cut power immediately after enrollment, without any later FLUSH to hide an omission.
        }
        rig.restart();
        auto recovered = rig.open();
        finish_native_rebuild(*recovered);
        check(
            recovered_prefix(*recovered, 0, 0, length, length),
            "the enrollment checkpoint recovers the sealed stripes and tail in both orders"
        );
    }
}

// F8, replacement under load (J5a, N4; deferred from S1-11): appenders with staged data keep running while
// a member replacement starts. Its exclusive section closes admission, writes every staged batch and
// checkpoints before the store changes the roster, so the rebuild's recover() finds every completed request
// represented (it refuses otherwise, 4.7.1) and nothing completed before the replacement is lost. Writes
// are refused while the metadata enrollment runs and resume after it; the rebuild then completes under load.
void native_concurrency_replacement()
{
    for (std::uint64_t seed = 1; seed <= 4; ++seed)
    {
        const raid_config config{raid_layout::raid5, 4};
        const physical_geometry geometry{512, 4096, 4096, 0, 0};
        constexpr std::uint32_t logical = 4;     // the appenders' zones
        constexpr std::uint32_t staged_zone = 4; // staged by this thread just before the replacement
        native_rig source(config);
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            source.media[i] = std::make_shared<zoned_media_image>("disk-" + std::to_string(i), geometry, logical + 3);
        }
        source.restart();
        {
            stripe_array created(source.metadata.create(), source.devices, logical + 1, 1024);
            created.close();
        }
        native_replacement_rig rig(source);
        std::vector<zone_oracle> oracle(logical);
        std::uint64_t capacity = 0;
        std::uint64_t staged_bytes = 0;
        std::vector<std::uint64_t> starts;
        {
            array_options options;
            options.io = std::make_shared<io::engine>(io::backend::simulated, seed);
            options.threads = 1;
            stripe_array array(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices, options);
            capacity = array.report_zones()[0].capacity * 512;
            for (const auto& report : array.report_zones())
            {
                starts.push_back(report.start);
            }
            f8_failure failure;
            std::atomic<bool> stop{false};
            std::atomic<std::uint64_t> refused{0};
            std::vector<std::thread> threads;
            threads.reserve(logical + 3);
            for (std::uint32_t zone = 0; zone < logical; ++zone)
            {
                threads.emplace_back(
                    [&, zone]
                    {
                        try
                        {
                            std::mt19937_64 random(seed * 16 + zone);
                            auto& o = oracle[zone];
                            while (!stop && !failure.failed())
                            {
                                const auto at = o.written.load();
                                const auto length = std::min<std::uint64_t>(512 * (1 + random() % 8), capacity - at);
                                if (length == 0)
                                {
                                    break;
                                }
                                try
                                {
                                    (void)array.append(zone, pattern_bytes(zone, 0, at, length));
                                    o.written = at + length;
                                }
                                catch (const error& e)
                                {
                                    // Writes wait out the metadata enrollment (2.2: membership changes are
                                    // administration); nothing else may fail.
                                    if (e.code != errc::read_only)
                                    {
                                        throw;
                                    }
                                    ++refused;
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                }
                            }
                        }
                        catch (const std::exception& e)
                        {
                            failure.record(e.what());
                        }
                    }
                );
            }
            // The last seeds add explicit FLUSHes. Even without one the staging timer can drain a batch.
            for (int flusher = 0; flusher < (seed > 2 ? 3 : 0); ++flusher)
            {
                threads.emplace_back(
                    [&]
                    {
                        try
                        {
                            while (!stop && !failure.failed())
                            {
                                array.flush();
                            }
                        }
                        catch (const std::exception& e)
                        {
                            failure.record(std::string("a FLUSH failed: ") + e.what());
                        }
                    }
                );
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5)); // the appenders are still writing
            std::vector<std::uint64_t> floors;
            floors.reserve(logical);
            for (auto& o : oracle)
            {
                floors.push_back(o.written);
            }
            std::string error;
            try
            {
                // Any flusher can drain this batch before begin_replacement. Check this zone's contents
                // below, including after restart. The isolated test above checks who wrote the batch.
                staged_bytes = 2 * array.stripe_bytes() + 512;
                (void)array.append(staged_zone, pattern_bytes(staged_zone, 0, 0, staged_bytes));
                array.begin_replacement(rig.replacements);
                // J5c's recover() refuses unrepresented completions.
                for (unsigned step = 0; !array.step_rebuild(1_MiB); ++step)
                {
                    check(step < 100000, "the rebuild under load terminates");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            catch (const std::exception& e)
            {
                error = e.what();
            }
            stop = true;
            for (auto& t : threads)
            {
                t.join();
            }
            check(error.empty(), error.c_str());
            check(!failure.failed(), failure.message.c_str());
            check(array.redundancy_restored(), "the replacement under load completes its rebuild");
            for (std::uint32_t zone = 0; zone < logical; ++zone)
            {
                check(oracle[zone].written >= floors[zone], "writes completed before the replacement are kept");
                check(
                    recovered_prefix(array, zone, 0, oracle[zone].written, oracle[zone].written),
                    "every completed write reads back after the replacement"
                );
            }
            check(
                recovered_prefix(array, staged_zone, 0, staged_bytes, staged_bytes),
                "the batch staged before the replacement reads back"
            );
            std::cout << "  replacement under load, seed " << seed << ": " << refused
                      << " writes refused during enrollment\n";
            array.flush();
        }
        // A power cut after the final FLUSH: the rebuilt roster recovers every completed write.
        rig.restart();
        auto recovered = rig.open();
        for (std::uint32_t zone = 0; zone < logical; ++zone)
        {
            check(
                recovered_prefix(*recovered, zone, 0, oracle[zone].written, oracle[zone].written),
                "the rebuilt array recovers every flushed write"
            );
        }
        check(
            recovered_prefix(*recovered, staged_zone, 0, staged_bytes, staged_bytes),
            "the rebuilt array recovers the batch staged before the replacement"
        );
    }
    if constexpr (per_request_durability)
    {
        return; // nothing is staged
    }
    // Deterministic (S1-12b review): a FLUSH writes a staged batch after the replacement's drain and before
    // its own submission, outside any request. The job finds the batch in flight under L4 and drains again,
    // so its checkpoint covers every completion and the FLUSH never commits into the enrollment.
    const raid_config config{raid_layout::raid5, 4};
    const physical_geometry geometry{512, 4096, 4096, 0, 0};
    constexpr std::uint32_t logical = 2;
    native_rig source(config);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        source.media[i] = std::make_shared<zoned_media_image>("disk-" + std::to_string(i), geometry, logical + 3);
    }
    source.restart();
    {
        stripe_array created(source.metadata.create(), source.devices, logical, 1024);
        created.close();
    }
    // One FLUSH owns the batch. A second FLUSH observes it but owns
    // nothing. Finish the first and replace a member while the observer
    // is suspended between checking the FIFO and entering its wait.
    {
        native_replacement_rig changing(source);
        std::promise<void> owner;
        std::promise<void> observer;
        std::promise<void> finish;
        std::promise<void> resume;
        auto finish_gate = finish.get_future().share();
        auto resume_gate = resume.get_future().share();
        std::atomic<int> step{0};
        array_options opts;
        opts.test_hook = [&](std::string_view point, std::uint64_t)
        {
            auto expected = 0;
            if (point == "flush.forced" && step.compare_exchange_strong(expected, 1))
            {
                owner.set_value();
                finish_gate.wait();
            }
            expected = 1;
            if (point == "flush.observer" && step.compare_exchange_strong(expected, 2))
            {
                observer.set_value();
                resume_gate.wait();
            }
            return false;
        };
        stripe_array a(checkpoint_store::assemble(changing.base.metadata.devices), changing.base.devices, opts);
        const auto length = 2 * a.stripe_bytes() + 512;
        a.append(0, pattern_bytes(0, 0, 0, length));
        auto first = std::async(std::launch::async, [&] { a.flush(); });
        const auto timeout = std::chrono::seconds(10);
        const auto submitted = owner.get_future().wait_for(timeout);
        auto second = std::async(std::launch::async, [&] { a.flush(); });
        const auto observed = observer.get_future().wait_for(timeout);
        finish.set_value();
        try
        {
            first.get();
            a.begin_replacement(changing.replacements);
        }
        catch (...)
        {
            resume.set_value();
            throw;
        }
        resume.set_value();
        second.get();
        check(
            submitted == std::future_status::ready && observed == std::future_status::ready,
            "a second FLUSH observes another thread's batch before replacement"
        );
        finish_native_rebuild(a);
        check(recovered_prefix(a, 0, 0, length, length), "observer survives replacement and preserves flushed data");
    }
    native_replacement_rig rig(source);
    std::atomic<int> phase{0};
    std::promise<void> drained;
    std::promise<void> forced;
    std::promise<void> go_job;
    std::promise<void> go_flush;
    const auto job_gate = go_job.get_future().share();
    const auto flush_gate = go_flush.get_future().share();
    array_options options;
    options.test_hook = [&](const char* point, std::uint64_t)
    {
        const std::string_view p(point);
        auto expected = 1;
        if (p == "jobs.drained" && phase.compare_exchange_strong(expected, 2))
        {
            drained.set_value();
            job_gate.wait();
        }
        expected = 2;
        if (p == "flush.forced" && phase.compare_exchange_strong(expected, 3))
        {
            forced.set_value();
            flush_gate.wait();
        }
        return false;
    };
    stripe_array array(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices, options);
    const auto bytes = 2 * array.stripe_bytes() + 512;
    (void)array.append(0, pattern_bytes(0, 0, 0, bytes));
    phase = 1;
    auto job = std::async(std::launch::async, [&] { array.begin_replacement(rig.replacements); });
    check(drained.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready, "the job drained");
    auto flushed = std::async(std::launch::async, [&] { array.flush(); });
    check(forced.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready, "the FLUSH forced");
    go_job.set_value();
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the job reaches its recheck
    go_flush.set_value();
    std::string failed;
    for (auto* f : {&flushed, &job})
    {
        try
        {
            f->get();
        }
        catch (const std::exception& e)
        {
            failed = e.what();
        }
    }
    check(failed.empty(), "a FLUSH racing the replacement's drain fails neither");
    for (unsigned step = 0; !array.step_rebuild(1_MiB); ++step)
    {
        check(step < 100000, "the rebuild terminates");
    }
    check(recovered_prefix(array, 0, 0, bytes, bytes), "the batch the FLUSH wrote is kept");
}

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

// F8 with sequential readers beside the random one (S1-15): reads hold no lock across their member I/O, read
// ahead and use the stripe cache while appends, FLUSHes and resets race them; RAID10 adds its copy choice.
// The rank check, the oracles and TSan (CI) apply as in F8.
void native_concurrency_reads()
{
    f8_run({raid_layout::raid10, 4}, 41, std::chrono::milliseconds(300), true);
    f8_run({raid_layout::raid5, 4}, 42, std::chrono::milliseconds(300), true);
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

// The pipeline tests hold tickets at their member writes, which staging (S1-12b) would leave in RAM with
// the requests already complete: they run write-through, as every FUA or indexed write still does.
array_options write_through()
{
    array_options options;
    options.staging = false;
    return options;
}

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

namespace tau::shora::test
{
// The asynchronous pipeline (RFC 0023 S1-12a): writes of one zone complete in admission order whatever
// order their member writes complete in, drain fairness between back-to-back jobs, the admission budgets
// and the prefetch of cold index pages.
void native_pipeline_interleavings()
{
    using namespace std::chrono_literals;
    // A write whose member writes completed is held before it may be installed: a later write of the same
    // zone from another thread completes its member writes too, but neither returns nor moves the zone's
    // write pointer until the earlier one is installed (its installer installs both).
    {
        hooked_array h(write_through());
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1)); // the band is checked once
        gate g;
        std::thread::id first_id;
        std::mutex id_mutex;
        *h.hook = [&](const char* point, std::uint64_t value)
        {
            std::unique_lock lock(id_mutex);
            if (std::string_view(point) == "ticket.written" && value == 0 && std::this_thread::get_id() == first_id
                && g.stage == 0)
            {
                lock.unlock();
                g.set(1);
                g.wait_for(2);
            }
            return false;
        };
        std::atomic<bool> failed{false};
        std::thread first(
            [&]
            {
                {
                    const std::scoped_lock lock(id_mutex);
                    first_id = std::this_thread::get_id();
                }
                try
                {
                    a.append(0, byte_buffer(stripe, 2));
                }
                catch (const std::exception&)
                {
                    failed = true;
                }
            }
        );
        check(g.wait_for(1), "the first write's member writes completed");
        std::atomic<bool> returned{false};
        std::thread second(
            [&]
            {
                try
                {
                    a.append(0, byte_buffer(stripe, 3));
                    returned = true;
                }
                catch (const std::exception&)
                {
                    failed = true;
                }
            }
        );
        std::this_thread::sleep_for(200ms);
        const bool early = returned || failed;
        std::uint64_t wp = 0;
        try
        {
            wp = a.report_zones()[0].wp - h.start(0);
        }
        catch (const error&)
        {
            failed = true; // poisoned by a write installed out of order
        }
        g.set(2);
        first.join();
        second.join();
        *h.hook = nullptr;
        check(!failed && !early && wp == stripe / 512, "a later write of the zone waits for the earlier one");
        byte_buffer expected(stripe, 1);
        expected.insert(expected.end(), stripe, 2);
        expected.insert(expected.end(), stripe, 3);
        check(
            a.read(h.start(0), static_cast<std::uint32_t>(3 * stripe / 512)) == expected,
            "the zone holds the writes in admission order"
        );
        check(a.concurrency_stats().pipelined > 0, "the later write was admitted while the earlier was in flight");
    }
    // One thread keeps eight appends of one zone in flight through a view over simulated queues that
    // reorder member writes (16 seeds): the appends complete in submission order, each where it was
    // admitted, and the zone holds them all after a FLUSH and a cut of every cache.
    for (std::uint64_t seed = 0; seed < 16; ++seed)
    {
        auto options = write_through();
        options.io = std::make_shared<io::engine>(io::backend::simulated, seed);
        hooked_array h(options);
        auto view = h.array->open_view();
        const auto stripe = h.array->stripe_bytes();

        struct record
        {
            std::vector<int>* order = nullptr;
            int id = 0;
        };

        std::vector<int> order;
        std::vector<record> records(8);
        std::vector<volume_request> requests(8);
        std::vector<byte_buffer> data;
        byte_buffer expected;
        for (int i = 0; i < 8; ++i)
        {
            // Sub-stripe, whole-stripe and multi-stripe appends, so tails join the next stripes.
            data.emplace_back(
                static_cast<std::size_t>(
                    i % 3 == 0   ? 1536
                    : i % 3 == 1 ? stripe
                                 : 2 * stripe + 512
                ),
                i + 1
            );
            expected.insert(expected.end(), data.back().begin(), data.back().end());
            records[i] = {&order, i};
            auto& r = requests[i];
            r.op = volume_op::append;
            r.lba = h.start(1);
            r.data = data.back();
            r.context = &records[i];
            r.done = [](volume_request& done) noexcept
            {
                auto& rec = *static_cast<record*>(done.context);
                rec.order->push_back(done.result ? rec.id : -1);
            };
            view->submit(r);
        }
        while (view->poll(true))
        {
        }
        check(order == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}, "a zone's appends complete in admission order");
        std::uint64_t at = h.start(1);
        for (int i = 0; i < 8; ++i)
        {
            check(requests[i].result_lba == at, "each append reports where it was admitted");
            at += data[i].size() / 512;
        }
        h.array->flush();
        std::unique_ptr<native_rig> keep;
        check(
            h.crashed(keep)->read(h.start(1), static_cast<std::uint32_t>(expected.size() / 512)) == expected,
            "the flushed appends survive a cut of every cache"
        );
    }
    // Drain fairness: a request that waited while one job held admission closed is admitted before the
    // next job closes it again. The waiting request is held after it wakes until the next job has drained
    // or a while has passed; without fairness that job closes admission first and drains without it.
    {
        hooked_array h(write_through());
        auto& a = *h.array;
        gate held;
        std::atomic<bool> first_released{false};
        std::atomic<bool> next_drained{false};
        std::atomic<bool> admitted_before_next{false};
        std::thread::id first_id;
        std::thread::id next_id;
        std::thread::id writer_id;
        std::mutex ids;
        std::uint64_t admissions = 0;
        *h.hook = [&](const char* point, std::uint64_t)
        {
            const auto me = std::this_thread::get_id();
            std::thread::id first_job;
            std::thread::id next_job;
            std::thread::id writer;
            {
                const std::scoped_lock lock(ids);
                first_job = first_id;
                next_job = next_id;
                writer = writer_id;
            }
            const std::string_view p(point);
            if (p == "jobs.drained" && me == first_job && held.stage == 0)
            {
                held.set(1);
                held.wait_for(2);
            }
            else if (p == "jobs.drained" && me == next_job)
            {
                admitted_before_next = a.concurrency_stats().admissions > admissions;
                next_drained = true;
            }
            else if (p == "admission.woken" && me == writer)
            {
                const auto start = std::chrono::steady_clock::now();
                while (!next_drained && !(first_released && std::chrono::steady_clock::now() - start > 300ms))
                {
                    std::this_thread::sleep_for(5ms);
                }
            }
            return false;
        };
        admissions = a.concurrency_stats().admissions;
        std::thread first(
            [&]
            {
                {
                    const std::scoped_lock lock(ids);
                    first_id = std::this_thread::get_id();
                }
                a.checkpoint();
            }
        );
        check(held.wait_for(1), "the first job holds admission closed");
        std::thread writer(
            [&]
            {
                {
                    const std::scoped_lock lock(ids);
                    writer_id = std::this_thread::get_id();
                }
                a.append(0, byte_buffer(512, 7));
            }
        );
        std::this_thread::sleep_for(100ms); // the write waits for admission
        std::thread next(
            [&]
            {
                {
                    const std::scoped_lock lock(ids);
                    next_id = std::this_thread::get_id();
                }
                a.checkpoint();
            }
        );
        std::this_thread::sleep_for(50ms); // the next job waits for the first
        first_released = true;
        held.set(2);
        first.join();
        next.join();
        writer.join();
        *h.hook = nullptr;
        check(admitted_before_next, "a request waiting through one job enters before the next job");
    }
    // Admission budgets. queue_depth bounds the writes in flight: a view that submits more waits, and
    // completes its own earlier writes meanwhile. commit_hard_bytes bounds the pending journal state: a
    // stream of tail appends commits without any FLUSH once it is reached.
    {
        auto options = write_through();
        options.queue_depth = 2;
        // The stripe is 2 KiB. A seal retires its patch, so set the
        // threshold within a stripe to exercise pressure on a live tail.
        options.commit_hard_bytes = 1_KiB;
        hooked_array h(options);
        auto view = h.array->open_view();
        std::vector<volume_request> requests(6);
        const byte_buffer bytes(h.array->stripe_bytes(), 4);
        std::size_t most = 0;
        for (std::size_t i = 0; i < requests.size(); ++i)
        {
            auto& r = requests[i];
            r.op = volume_op::append;
            r.lba = h.start(0);
            r.data = std::span(const_cast<std::uint8_t*>(bytes.data()), bytes.size());
            view->submit(r);
            const auto submitted = std::span(requests).first(i + 1);
            most = std::max<std::size_t>(
                most,
                static_cast<std::size_t>(std::ranges::count_if(submitted, [](const auto& q) { return !q.completed; }))
            );
        }
        while (view->poll(true))
        {
        }
        check(
            std::ranges::all_of(requests, [](const auto& r) { return r.completed && r.result; }),
            "every write completed"
        );
        const auto stats = h.array->concurrency_stats();
        check(stats.budget_waits > 0 && most <= 2, "at most queue_depth writes are in flight");
        const auto sequence = h.array->checkpoint_sequence();
        for (int i = 0; i < 40; ++i)
        {
            h.array->append(2, byte_buffer(512, static_cast<std::uint8_t>(i)));
        }
        check(h.array->checkpoint_sequence() > sequence, "pending journal state beyond commit_hard_bytes commits");
    }
    // Prefetch: after a reassembly the checksum leaf of a zone is on media only. The write reads it at
    // admission, with no zone lock, so its installation never releases its locks to read it.
    {
        hooked_array h(write_through());
        const auto stripe = h.array->stripe_bytes();
        h.array->append(0, byte_buffer(4 * stripe, 5));
        h.array->close();
        h.array.reset();
        h.array = std::make_unique<stripe_array>(checkpoint_store::assemble(h.rig.metadata.devices), h.rig.devices);
        // Only zone 1's empty path stays cached.
        (void)h.array->read(h.start(1), 1);
        h.array->set_index_cache_pages("native/checksums", 1);
        h.array->set_index_cache_pages("native/checksums", 64);
        const auto reads = h.array->checksum_stats()->reads;
        h.array->append(0, byte_buffer(stripe, 6));
        check(h.array->checksum_stats()->reads > reads, "the write's cold checksum pages were read");
        check(h.array->concurrency_stats().cold_retries == 0, "they were read at admission, not at installation");
    }
}
} // namespace tau::shora::test

namespace tau::shora::test
{
namespace
{
// Fails the run (a hang cannot be unwound) when `done` is not set within `limit`.
class deadline
{
public:
    deadline(const char* what, std::chrono::seconds limit)
        : watchdog_(
              [this, what, limit]
              {
                  std::unique_lock lock(mutex_);
                  if (!cv_.wait_for(lock, limit, [&] { return done_; }))
                  {
                      std::cerr << "FAIL: deadlock: " << what << '\n';
                      std::_Exit(1);
                  }
              }
          )
    {
    }

    deadline(const deadline&) = delete;
    deadline& operator=(const deadline&) = delete;
    deadline(deadline&&) = delete;
    deadline& operator=(deadline&&) = delete;

    ~deadline()
    {
        {
            const std::scoped_lock lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        watchdog_.join();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread watchdog_;
};

// A data member whose writes to one band can be held, and whose flush can fail as a backend fault (an
// exception that is not a device error: the engine records it as a cut).
class gated_device final : public zoned_device
{
public:
    explicit gated_device(std::shared_ptr<zoned_device> inner)
        : inner_(std::move(inner))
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
        const auto band = offset / (geometry().zone_blocks * geometry().block_size);
        {
            std::unique_lock lock(mutex);
            if (held_band == band)
            {
                entered = true;
                cv.notify_all();
                cv.wait(lock, [&] { return held_band != band; });
            }
        }
        inner_->write(offset, bytes);
    }

    void flush() override
    {
        if (fail_flush)
        {
            throw std::runtime_error("simulated backend fault");
        }
        inner_->flush();
    }

    void manage_zone(std::uint32_t zone, zone_op operation) override
    {
        inner_->manage_zone(zone, operation);
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::uint64_t held_band = UINT64_MAX;
    bool entered = false;
    std::atomic<bool> fail_flush{false};

private:
    std::shared_ptr<zoned_device> inner_;
};
} // namespace

// Regressions from the S1-12a reviews; each failed on the code they reviewed (ASan for memory safety).
void native_pipeline_regression(unsigned which)
{
    using namespace std::chrono_literals;
    if (per_request_durability && (which == 4 || which == 6))
    {
        return; // D8 commits every write at once: no FLUSH finds one pending, no first band stays uncommitted
    }
    // A non-owner installing a ticket whose checksum page is cold releases its locks to read it; the
    // owner may install and free that ticket meanwhile. Four writers, two on one zone, a checkpointing
    // thread that keeps emptying the overlay, and a one-page checksum cache.
    if (which == 0)
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        for (std::uint32_t zone = 0; zone < 3; ++zone)
        {
            a.append(zone, byte_buffer(stripe, 1));
        }
        a.set_index_cache_pages("native/checksums", 1);
        std::atomic<bool> failed{false};
        std::atomic<int> writers{4};
        std::vector<std::thread> threads;
        threads.reserve(5);
        for (int k = 0; k < 4; ++k)
        {
            threads.emplace_back(
                [&, k]
                {
                    const auto zone = static_cast<std::uint32_t>(k < 2 ? 0 : k - 1);
                    for (int i = 0; i < 120 && !failed; ++i)
                    {
                        try
                        {
                            a.append(zone, byte_buffer(stripe, static_cast<std::uint8_t>(i)));
                        }
                        catch (const error&)
                        {
                            failed = true;
                        }
                    }
                    --writers;
                }
            );
        }
        threads.emplace_back(
            [&]
            {
                while (writers > 0 && !failed)
                {
                    try
                    {
                        a.checkpoint();
                    }
                    catch (const error&)
                    {
                        failed = true;
                    }
                    std::this_thread::sleep_for(2ms);
                }
            }
        );
        for (auto& t : threads)
        {
            t.join();
        }
        check(!failed, "cold installations by any thread complete every write");
    }
    // A view's `done` submits again while the queue depth is used up: the nested progress must not free a
    // ticket the outer one is finishing.
    if (which == 1)
    {
        array_options options;
        options.queue_depth = 2;
        options.io = std::make_shared<io::engine>(io::backend::simulated, 5);
        hooked_array h(options);
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.append(2, byte_buffer(stripe, 1));
        auto view = a.open_view();

        struct context
        {
            volume_view* view;
            std::uint64_t lba;
            byte_buffer bytes;
            std::deque<volume_request> extra;
            bool fired = false;
        } c{view.get(), h.start(0), byte_buffer(stripe, 7), {}, false};

        byte_buffer big(2 * stripe, 4);
        volume_request stripes; // member writes in flight
        stripes.op = volume_op::append;
        stripes.lba = h.start(0);
        stripes.data = big;
        view->submit(stripes);
        byte_buffer small(512, 5);
        volume_request tail; // tail only: ready at once
        tail.op = volume_op::append;
        tail.lba = h.start(1);
        tail.data = small;
        tail.context = &c;
        tail.done = [](volume_request& r) noexcept
        {
            auto& c = *static_cast<context*>(r.context);
            if (std::exchange(c.fired, true))
            {
                return;
            }
            for (int i = 0; i < 2; ++i)
            {
                auto& e = c.extra.emplace_back();
                e.op = volume_op::append;
                e.lba = c.lba;
                e.data = c.bytes;
                c.view->submit(e);
            }
        };
        view->submit(tail);
        while (view->poll(true))
        {
        }
        check(
            stripes.completed && tail.completed && c.extra.size() == 2 && c.extra[1].completed && c.extra[1].result,
            "a completion that submits again finishes every write"
        );
    }
    // A thread with a write in flight starts a job while another job drains that write: it completes its
    // own writes before it waits for the jobs lock (L3d).
    if (which == 2)
    {
        hooked_array h;
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        auto view = a.open_view();
        byte_buffer bytes(stripe, 2);
        volume_request r;
        r.op = volume_op::append;
        r.lba = h.start(0);
        r.data = bytes;
        view->submit(r); // in flight, not polled
        std::thread job([&] { a.checkpoint(); });
        std::this_thread::sleep_for(300ms); // the job holds L3d and drains the write
        {
            const deadline guard("a ticket owner waits for the jobs lock while that job drains it", 20s);
            a.checkpoint();
        }
        job.join();
        check(r.completed && r.result, "the drained write completed");
    }
    // Threaded mode over simulated queues of the default depth: 32 appends in flight from one view and a
    // FLUSH. The commit thread's barrier flushes are pending behind the view's writes; they must not wait
    // for the view's thread, which waits for the FLUSH.
    if (which == 3)
    {
        array_options options;
        options.threads = 1;
        options.io = std::make_shared<io::engine>(io::backend::simulated, 1);
        hooked_array h(options);
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1));
        a.append(1, byte_buffer(stripe, 1)); // completed and not durable: the FLUSH has a barrier
        auto view = a.open_view();
        std::vector<byte_buffer> data(32, byte_buffer(stripe, 3));
        std::vector<volume_request> writes(32);
        for (std::size_t i = 0; i < writes.size(); ++i)
        {
            writes[i].op = volume_op::append;
            writes[i].lba = h.start(0);
            writes[i].data = data[i];
            view->submit(writes[i]);
        }
        volume_request flush;
        flush.op = volume_op::flush;
        {
            const deadline guard("a FLUSH behind a view's 32 pending writes in the simulated window", 20s);
            view->submit(flush);
            while (view->poll(true))
            {
            }
        }
        check(
            flush.result && std::ranges::all_of(writes, [](const auto& w) { return w.completed && w.result; }),
            "all completed"
        );
    }
    // A thread whose member write the backend still holds when another thread's batch meets a cut quiesces
    // the engine itself before it frees the write (thread queues: the abandon waits for the worker).
    if (which == 4)
    {
        native_rig rig({raid_layout::stripe, 2});
        for (auto& media : rig.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 4096, 4096, 0, 0}, 6);
        }
        rig.restart();
        std::vector<std::shared_ptr<gated_device>> gated;
        std::vector<std::shared_ptr<zoned_device>> devices;
        devices.reserve(rig.devices.size());
        for (const auto& d : rig.devices)
        {
            devices.push_back(gated.emplace_back(std::make_shared<gated_device>(d)));
        }
        auto options = write_through();
        options.io = std::make_shared<io::engine>(io::backend::threads);
        stripe_array a(rig.metadata.create(), devices, 3, 1024, false, options);
        const auto stripe = a.stripe_bytes();
        const auto start = a.report_zones()[0].start;
        a.append(0, byte_buffer(stripe, 1));
        a.append(1, byte_buffer(stripe, 1)); // completed: the next FLUSH flushes every member
        const auto band = a.zone_bands()[0];
        {
            const std::scoped_lock lock(gated[1]->mutex);
            gated[1]->held_band = band;
        }
        std::atomic<bool> writer_returned{false};
        std::thread writer(
            [&]
            {
                try
                {
                    a.append(0, byte_buffer(stripe, 2));
                }
                catch (const std::exception&)
                {
                    // the abandoned write fails: the array is poisoned
                    writer_returned = true;
                    return;
                }
                writer_returned = true;
            }
        );
        {
            std::unique_lock lock(gated[1]->mutex);
            check(gated[1]->cv.wait_for(lock, 10s, [&] { return gated[1]->entered; }), "the member write is held");
        }
        gated[0]->fail_flush = true;
        std::thread flusher(
            [&]
            {
                try
                {
                    a.flush();
                }
                catch (const std::exception&)
                {
                    return; // the cut fails the FLUSH
                }
            }
        );
        for (int i = 0; i < 100 && !writer_returned; ++i)
        {
            std::this_thread::sleep_for(10ms);
        }
        const bool early = writer_returned;
        {
            const std::scoped_lock lock(gated[1]->mutex);
            gated[1]->held_band = UINT64_MAX;
        }
        gated[1]->cv.notify_all();
        writer.join();
        flusher.join();
        check(!early, "a write the backend holds is not freed before the engine let go of it");
        (void)start;
    }
    // ready_band: after a job that may move bands or change members (here a maintenance step), the next
    // write to a zone checks its band again instead of trusting the pointer it checked before; a member
    // whose pointer moved meanwhile makes it remap.
    if (which == 5)
    {
        native_rig rig({raid_layout::raid5, 3});
        for (auto& media : rig.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 512, 512, 0, 0}, 5);
        }
        rig.restart();
        stripe_array a(rig.metadata.create(), rig.devices, 2, 1024);
        const auto stripe = a.stripe_bytes();
        byte_buffer expected(2 * stripe, 1);
        a.append(0, expected); // the band is checked
        a.checkpoint();
        a.begin_maintenance(stripe_maintenance_kind::scrub);
        a.step_maintenance(1024);
        a.pause_maintenance(true);
        const auto band = a.zone_bands()[0];
        // The pointer of member 0's band moves behind the array's back.
        const auto& g = rig.devices[0]->geometry();
        rig.devices[0]->write(band * g.zone_blocks * g.block_size + stripe, byte_buffer(512, 9));
        a.append(0, byte_buffer(stripe, 2));
        expected.insert(expected.end(), stripe, 2);
        check(a.zone_bands()[0] != band, "the write checked the band again and remapped");
        check(
            a.read(a.report_zones()[0].start, static_cast<std::uint32_t>(expected.size() / 512)) == expected,
            "the zone holds its writes"
        );
    }
    // A first band is committed by the next FLUSH, not at allocation (5.4). Cut after its stripes and
    // before any commit: no assembly owns it, a writable one resets it (B1, audited at every reset), and
    // the reserved spares are unchanged.
    if (which == 6)
    {
        native_rig rig({raid_layout::raid5, 3});
        std::uint32_t band = 0;
        std::uint32_t spares = 0;
        std::unique_ptr<native_rig> crashed;
        {
            // Batches of one stripe go to the members at once, unflushed (S1-12b staging otherwise keeps
            // them in RAM until the FLUSH that commits them).
            array_options options;
            options.zone_batch_bytes = 1;
            stripe_array a(rig.metadata.create(), rig.devices, 2, 1024, false, options);
            spares = a.journal_layout().reserved_spares;
            a.append(0, byte_buffer(2 * a.stripe_bytes(), 9));
            band = a.zone_bands()[0];
            crashed = std::make_unique<native_rig>(rig.fork(power_cut_policy::persist_all));
        }
        check(crashed->devices[0]->report_zone(band).wp != 0, "the first band's stripes reached the media");
        {
            const stripe_array recovered(
                checkpoint_store::assemble(crashed->metadata.devices, false),
                crashed->devices
            );
            check(recovered.zone_bands()[0] == UINT32_MAX, "no assembly owns an uncommitted first band");
        }
        f8_failure failure;
        std::vector<std::shared_ptr<zoned_device>> audited;
        audited.reserve(crashed->devices.size());
        for (std::uint32_t i = 0; i < crashed->devices.size(); ++i)
        {
            audited.push_back(std::make_shared<audited_device>(crashed->devices[i], *crashed, i == 0, failure));
        }
        audited_device::resets = 0;
        array_options unstaged;
        unstaged.zone_batch_bytes = 1;
        stripe_array writable(checkpoint_store::assemble(crashed->metadata.devices), audited, unstaged);
        check(writable.journal_layout().reserved_spares == spares, "the reserved spares are unchanged");
        // The next first band's reclaim resets the stale band before anything takes it.
        const auto stripe = writable.stripe_bytes();
        writable.append(0, byte_buffer(stripe, 10));
        check(!failure.failed() && audited_device::resets > 0, "the stale band is reset, and no durably owned one");
        const auto now = writable.zone_bands()[0];
        for (const auto& d : crashed->devices)
        {
            const auto physical = d->report_zone(band);
            check(
                now == band ? physical.wp == stripe / 2 : physical.wp == 0 && physical.state == zone_state::empty,
                "the stale band holds nothing of the cut write"
            );
        }
        check(
            writable.read(writable.report_zones()[0].start, static_cast<std::uint32_t>(stripe / 512))
                == byte_buffer(stripe, 10),
            "the zone takes a band again"
        );
    }
    // A `done` that starts a job while later tickets of the same poll are still ending: every ended ticket
    // has left its operation before any completion runs, so the job's drain does not wait for its own
    // thread.
    if (which == 7)
    {
        hooked_array h;
        auto& a = *h.array;
        auto view = a.open_view();
        byte_buffer bytes(512, 3);
        volume_request x;
        volume_request y;
        for (auto* r : {&x, &y})
        {
            r->op = volume_op::append;
            r->lba = h.start(r == &x ? 1 : 2);
            r->data = bytes;
        }
        x.context = &a;
        x.done = [](volume_request& r) noexcept
        {
            try
            {
                static_cast<stripe_array*>(r.context)->checkpoint();
            }
            catch (const error&)
            {
                r.result = fail(errc::io, "checkpoint failed");
            }
        };
        view->submit(x);
        view->submit(y);
        {
            const deadline guard("a completion's job waits for a ticket of the same poll", 20s);
            while (view->poll(true))
            {
            }
        }
        check(x.result && y.result && y.completed, "a completion may start a job");
    }
    // The staging timer never waits for another thread's ticket (S1-12b review): a FUA ticket heads zone 0,
    // its owner never reaps it while its FLUSH waits for a capture, and a batch is staged behind it after the
    // FLUSH took its target. The timer leaves that batch for a later check, so the commit thread serves the
    // capture; writing it would leave the commit thread waiting on the ticket, and the FLUSH on the thread.
    if (which == 8)
    {
        if constexpr (per_request_durability)
        {
            return; // nothing is staged
        }
        array_options options;
        options.threads = 1;
        options.staging_interval = std::chrono::milliseconds(20);
        hooked_array h(options);
        auto& a = *h.array;
        const auto stripe = a.stripe_bytes();
        a.append(0, byte_buffer(stripe, 1)); // the band is checked once
        std::atomic<int> phase{0};
        std::promise<void> forced;
        std::promise<void> staged;
        auto staged_gate = staged.get_future().share();
        *h.hook = [&](const char* point, std::uint64_t)
        {
            auto expected = 1;
            if (std::string_view(point) == "flush.forced" && phase.compare_exchange_strong(expected, 2))
            {
                forced.set_value();
                staged_gate.wait();
            }
            return false;
        };
        byte_buffer fua_bytes(stripe, 2);
        auto owner = std::async(
            std::launch::async,
            [&]
            {
                auto view = a.open_view();
                volume_request f;
                f.op = volume_op::append;
                f.fua = true;
                f.data = fua_bytes;
                view->submit(f); // in flight: only this thread reaps it
                phase = 1;
                volume_request flush;
                flush.op = volume_op::flush;
                const auto result = view->run(flush);
                while (view->poll(true))
                {
                }
                return static_cast<bool>(result) && static_cast<bool>(f.result);
            }
        );
        check(forced.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready, "the FLUSH forced");
        a.append(0, byte_buffer(2 * stripe, 3));                     // staged behind the FUA ticket
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the timer checks several times
        staged.set_value();
        check(owner.wait_for(std::chrono::seconds(10)) == std::future_status::ready, "the FLUSH completes");
        check(owner.get(), "the FUA write and the FLUSH succeed");
        a.flush();
        std::unique_ptr<native_rig> keep;
        check(
            h.crashed(keep)->report_zones()[0].wp - h.start(0) == 4 * stripe / 512,
            "every write survives the final FLUSH"
        );
    }
    // After poison no ticket can install. A later writer that has all its
    // completions must be able to retire even if the FIFO head's owner is
    // waiting for that writer before it polls again.
    if (which == 9 && !per_request_durability)
    {
        for (bool fail_write : {false, true})
        {
            const deadline guard("poisoned ticket behind an idle owner", 10s);
            hooked_array h(write_through());
            auto& a = *h.array;
            byte_buffer data(a.stripe_bytes(), 3);
            a.append(0, data);
            gate held;
            auto first = std::async(
                std::launch::async,
                [&]
                {
                    auto view = a.open_view();
                    volume_request request;
                    request.op = volume_op::append;
                    request.data = data;
                    view->submit(request);
                    held.set(1);
                    const bool released = held.wait_for(2);
                    while (view->poll(true))
                    {
                    }
                    return released && request.completed && request.result.code() == errc::io;
                }
            );
            check(held.wait_for(1), "first ticket submitted");
            auto view = a.open_view();
            unsigned calls = 0;
            volume_request later;
            later.op = volume_op::append;
            later.data = data;
            later.context = &calls;
            later.done = [](volume_request& r) noexcept { ++*static_cast<unsigned*>(r.context); };
            auto& scheduler = *h.rig.metadata.scheduler;
            if (fail_write)
            {
                scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
            }
            view->submit(later);
            check(!later.completed, "second owner has an outstanding ticket");
            if (!fail_write)
            {
                scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
                rejects([&] { a.flush(); });
            }
            const bool retired = !view->poll(false) && later.completed;
            held.set(2);
            check(first.get(), "earlier ticket also fails after poison");
            while (view->poll(true))
            {
            }
            check(
                retired && calls == 1 && later.result.code() == errc::io,
                "poison retires a later owner exactly once"
            );
        }
    }
    // FLUSH can force several batches. A failed one must not leave
    // requests on this thread's list when its caller unwinds.
    if (which == 10 && !per_request_durability)
    {
        const deadline guard("poison between forcing and waiting", 10s);
        array_options options;
        options.io = std::make_shared<io::engine>(io::backend::simulated);
        hooked_array h(options);
        auto& a = *h.array;
        auto view = a.open_view();
        const byte_buffer data(a.stripe_bytes(), 7);
        a.append(1, data);
        a.append(2, data);
        *h.hook = [&](std::string_view point, std::uint64_t)
        {
            if (point == "flush.forced")
            {
                auto& scheduler = *h.rig.metadata.scheduler;
                scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
                std::async(std::launch::async, [&] { rejects([&] { a.append(0, data, true); }); }).get();
            }
            return false;
        };
        rejects([&] { a.flush(); });
        const auto trace = options.io->trace();
        const auto completed = std::ranges::count(trace, true, &io::sim_event::completion);
        while (view->poll(true))
        {
        }
        check(a.concurrency_stats().forced == 2, "FLUSH forced two batches");
        check(a.poisoned() && completed * 2 == std::ssize(trace), "failed FLUSH drained its own member I/O");
    }
    // A foreground failure must release a drain waiter even while
    // a physical reset is still in flight on the paced queue.
    if (which == 11 && !per_request_durability)
    {
        const deadline guard("poisoned reset drain", 10s);
        gate held;
        array_options options;
        options.deferred_reset_limit = 4;
        options.pace_resets = true;
        hooked_array h(options);
        auto& a = *h.array;
        *h.hook = [&](std::string_view point, std::uint64_t)
        {
            if (point == "reset.deferred")
            {
                held.set(1);
                require(held.wait_for(2, 5s), errc::io, "reset gate timed out");
            }
            return false;
        };
        a.create_volume("v", 3);
        auto lease = a.acquire_volume("v");
        const byte_buffer data(a.stripe_bytes(), 3);
        a.append_volume("v", 0, data, lease);
        a.append_volume("v", 1, data, lease);
        a.flush();
        a.reset_volume_zones("v", std::array{0U}, lease);
        check(held.wait_for(1, 3s), "paced reset in flight");
        auto drain = std::async(std::launch::async, [&] { a.drain_resets(); });
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (!a.concurrency_stats().reset_waits && std::chrono::steady_clock::now() < until)
        {
            std::this_thread::sleep_for(1ms);
        }
        check(a.concurrency_stats().reset_waits != 0, "drain waiting on physical reset");
        auto& scheduler = *h.rig.metadata.scheduler;
        scheduler.plan = fault_plan{scheduler.events, fault_kind::io_error};
        rejects([&] { a.append_volume("v", 1, data, lease, true); });
        const bool woke = drain.wait_for(2s) == std::future_status::ready;
        held.set(2);
        check(woke && a.poisoned(), "foreground poison woke the reset waiter");
        rejects([&] { drain.get(); });
    }
}
} // namespace tau::shora::test
