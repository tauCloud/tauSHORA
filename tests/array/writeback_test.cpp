// The native write-back contract (RFC 0023 S1-8a): writes complete before they are durable, FLUSH
// and FUA commit with coverage, reset and finish commit synchronously, the commit timer, close(), a
// destructor without I/O and poison => EIO, plus the F3 volatile-cache matrix.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
template <class F>
void rejects_with(errc code, F&& f, const char* message)
{
    bool rejected = false;
    try
    {
        f();
    }
    catch (const error& e)
    {
        rejected = e.code == code;
    }
    check(rejected, message);
}

byte_buffer zone_data(const stripe_array& array, std::uint32_t zone)
{
    const auto report = array.report_zones()[zone];
    return array.read(report.start, static_cast<std::uint32_t>(report.wp - report.start));
}

std::unique_ptr<stripe_array> reopen(native_rig& rig, bool writable = true)
{
    auto store = checkpoint_store::assemble(rig.metadata.devices, writable);
    if (writable && !store.healthy())
    {
        store.begin_repair();
        complete_maintenance(store);
    }
    return std::make_unique<stripe_array>(std::move(store), rig.devices);
}
} // namespace

void native_queued_runs()
{
    if constexpr (per_request_durability)
    {
        return;
    }
    for (const bool mixed : {false, true})
    {
        native_rig rig({raid_layout::stripe, 2});
        for (auto& media : rig.media)
        {
            media = std::make_shared<zoned_media_image>(
                media->data->identity,
                physical_geometry{4096, 2048, 2048, 0, 0},
                4
            );
        }
        rig.restart();
        std::array<native_io_counts*, 2> counts{};
        for (std::size_t i = 0; i < counts.size(); ++i)
        {
            auto counter = std::make_shared<native_io_counts>();
            counter->queued_write_bytes = mixed && i == 1 ? 2_MiB : 4_MiB;
            counts[i] = counter.get();
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], counter);
        }
        stripe_array array(rig.metadata.create(), rig.devices, 2, 64_KiB);
        auto view = array.open_view();
        byte_buffer expected;
        for (unsigned i = 0; i < 9; ++i)
        {
            byte_buffer data(1_MiB, static_cast<std::uint8_t>(i + 1));
            volume_request write;
            write.op = volume_op::append;
            write.data = data;
            check(static_cast<bool>(view->run(write)), "stage a sequential request");
            expected.insert(expected.end(), data.begin(), data.end());
        }
        const auto expected_runs = mixed ? 0U : 1U;
        check(array.concurrency_stats().batches == expected_runs, "choose a common staging size");
        volume_request flush;
        flush.op = volume_op::flush;
        check(static_cast<bool>(view->run(flush)), "flush the short final run");
        for (const auto* counter : counts)
        {
            check(counter->large_runs == expected_runs, "only coalesce when every adapter permits it");
            check(counter->written == expected.size() / 2, "transfer each shard exactly once");
        }
        auto crashed = rig.fork(power_cut_policy::drop_all);
        auto recovered = reopen(crashed, false);
        const auto blocks = 1_MiB / recovered->block_size();
        for (std::size_t pos = 0; pos < expected.size(); pos += 1_MiB)
        {
            auto read = recovered->read(pos / recovered->block_size(), blocks);
            check(
                std::ranges::equal(read, std::span(expected).subspan(pos, 1_MiB)),
                "flushed runs survive volatile-cache loss"
            );
        }
        if (!mixed)
        {
            // The fallback adapter can fail after the first 2 MiB of a larger
            // run reached the disk. Never retry at the old write pointer.
            view.reset();
            unsigned writes = 0;
            counts[0]->before_write = [&]
            {
                if (++writes == 2)
                {
                    throw error(errc::io, "partial member run");
                }
            };
            array.append(1, byte_buffer(6_MiB, 17));
            rejects_with(errc::io, [&] { array.flush(); }, "a partial member run fails FLUSH");
            check(array.poisoned() && writes == 2, "a partial member run poisons without retry");
            counts[0]->before_write = {};
        }
    }
}

void native_writeback_contract()
{
    if constexpr (per_request_durability)
    {
        // D8: every write commits before it completes; F9 runs the fault suites in that build.
        native_rig rig({raid_layout::raid5, 3});
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
        const auto commits = array.checkpoint_sequence();
        array.append(0, byte_buffer(512, 3));
        check(array.checkpoint_sequence() == commits + 1, "a D8 write commits before it completes");
        auto crashed = rig.fork(power_cut_policy::drop_all);
        check(zone_data(*reopen(crashed, false), 0) == byte_buffer(512, 3), "a D8 write is durable on completion");
        return;
    }
    // Acceptance (RFC 0023 11, S1-8a): a 4 KiB write without FLUSH issues no flush and no metadata
    // write; a FLUSH costs at most one flush per data flush domain plus `replicas` FUA writes.
    {
        native_rig rig({raid_layout::raid5, 4}, 4096);
        auto data = std::make_shared<native_io_counts>();
        auto meta = std::make_shared<metadata_counts>();
        for (std::size_t i = 0; i < rig.devices.size(); ++i)
        {
            rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], data);
            rig.metadata.devices[i] = std::make_shared<counted_metadata>(rig.metadata.devices[i], meta);
        }
        stripe_array array(rig.metadata.create(), rig.devices, 2, 4096);
        array.append(0, byte_buffer(12_KiB, 5)); // allocates the band (a remap commit) and seals a stripe
        array.flush();
        const auto layout = array.journal_layout();
        const auto initial = array.concurrency_stats();
        auto reset = [&]
        {
            *data = {};
            *meta = {};
        };
        reset();
        const auto commits = array.checkpoint_sequence();
        array.append(0, byte_buffer(4_KiB, 7));
        check(
            data->data_flushes == 0 && data->written == 0 && meta->flushes == 0 && meta->writes == 0 && meta->fua == 0
                && array.checkpoint_sequence() == commits,
            "a 4 KiB write without FLUSH issues no flush and no write: its tail stays in RAM"
        );
        array.append(0, byte_buffer(8_KiB, 9));
        // S1-12b: a stripe-completing write is staged in RAM; the FLUSH writes its batch, then commits.
        check(
            data->data_flushes == 0 && data->written == 0 && meta->flushes == 0 && meta->writes == 0 && meta->fua == 0,
            "a stripe-completing write is staged in RAM"
        );
        array.flush();
        check(data->written == 16_KiB, "the FLUSH writes the staged batch");
        std::cout << "  FLUSH after a sealed stripe: " << data->data_flushes << " data flushes, " << meta->flushes
                  << " metadata flushes, " << meta->fua << " FUA writes\n";
        check(
            data->data_flushes == 4 && meta->flushes == 0 && meta->writes == 0 && meta->fua == 2
                && array.checkpoint_sequence() == commits + 1 && array.journal_layout().epoch == layout.epoch,
            "a FLUSH is one flush per written domain (4 members) and replicas (2) FUA writes"
        );
        reset();
        array.flush();
        check(
            data->data_flushes == 0 && meta->fua == 0 && meta->writes == 0
                && array.checkpoint_sequence() == commits + 1,
            "a FLUSH with nothing completed since the last commit issues no I/O"
        );
        array.append(0, byte_buffer(4_KiB, 11));
        array.flush();
        std::cout << "  FLUSH of a 4 KiB tail-only write: " << data->data_flushes << " data flushes, " << meta->fua
                  << " FUA writes\n";
        check(
            data->data_flushes == 0 && meta->flushes == 0 && meta->fua == 2,
            "a tail-only FLUSH has no data to flush: replicas FUA writes only"
        );
        // FUA: durable when it completes, with everything completed before it.
        reset();
        array.append(1, byte_buffer(4_KiB, 15));
        array.append(0, byte_buffer(4_KiB, 17), true);
        check(meta->fua == 2 && data->data_flushes == 0, "a FUA tail write is one transaction");
        const auto stats = array.concurrency_stats();
        check(
            stats.full_checkpoints == initial.full_checkpoints
                && stats.journal_transactions == initial.journal_transactions + 3
                && stats.journal_groups == initial.journal_groups + 3,
            "journal groups exclude replica copies and checkpoints"
        );
        check(
            stats.flush_waits.count == initial.flush_waits.count + 2
                && stats.fua_waits.count == initial.fua_waits.count + 1
                && stats.flush_waits.max_ns <= stats.flush_waits.total_ns
                && stats.fua_waits.max_ns <= stats.fua_waits.total_ns,
            "only dirty FLUSH and FUA wait for durability"
        );
        auto crashed = rig.fork(power_cut_policy::drop_all);
        auto recovered = reopen(crashed, false);
        check(
            zone_data(*recovered, 1) == byte_buffer(4_KiB, 15) && zone_data(*recovered, 0).size() == 32_KiB,
            "a FUA write and the writes completed before it survive a cache loss"
        );
        // Members whose views share one flush domain need one flush between them. (The counted views only
        // claim it; nothing reads the media afterwards.)
        static const int shared_domain = 0;
        reset();
        data->domain = &shared_domain;
        array.append(0, byte_buffer(12_KiB, 13));
        array.flush();
        std::cout << "  FLUSH with one shared data flush domain: " << data->data_flushes << " data flushes, "
                  << meta->fua << " FUA writes\n";
        check(data->data_flushes == 1 && meta->fua == 2, "one flush per flush domain, not per member");
    }
    native_rig rig({raid_layout::raid5, 3});
    const auto stripe = 2048U;
    std::size_t destroyed = 0;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 3, 1024);
        array.append(0, byte_buffer(stripe + 512, 21));
        array.flush();
        array.append(0, byte_buffer(stripe, 23));
        array.append(1, byte_buffer(512, 25));
        // Lost suffix (2.2): the flushed prefix survives, the unflushed writes are absent.
        for (auto policy : {power_cut_policy::drop_all, power_cut_policy::persist_all})
        {
            auto crashed = rig.fork(policy);
            auto recovered = reopen(crashed, false);
            check(
                zone_data(*recovered, 0) == byte_buffer(stripe + 512, 21) && zone_data(*recovered, 1).empty(),
                "unflushed writes are lost as a suffix; the flushed prefix survives"
            );
        }
        // Reset and finish are durable on completion and carry the writes completed before them.
        array.manage(1, zone_op::finish);
        {
            auto crashed = rig.fork(power_cut_policy::drop_all);
            auto recovered = reopen(crashed, false);
            check(
                recovered->report_zones()[1].state == zone_state::full
                    && zone_data(*recovered, 0).size() == 2 * stripe + 512,
                "finish is durable on completion"
            );
        }
        // Open and close are volatile and complete without a commit.
        const auto commits = array.checkpoint_sequence();
        array.manage(0, zone_op::close);
        array.manage(0, zone_op::open);
        check(array.checkpoint_sequence() == commits, "open and close do not commit");
        // The dispatch path carries FUA (7.5).
        array.create_volume("v", 1);
        dispatch(array, {opcode::append, "v", 0, 1, byte_buffer(512, 27), true});
        {
            auto crashed = rig.fork(power_cut_policy::drop_all);
            check(
                reopen(crashed, false)->read_volume("v", 0, 1) == byte_buffer(512, 27),
                "a FUA frontend request is durable on completion"
            );
        }
        // The timer commits only once a completion has waited commit_interval (5 s by default).
        array.append(0, byte_buffer(512, 29));
        const auto before = array.checkpoint_sequence();
        array.tick();
        check(array.checkpoint_sequence() == before, "a fresh completion waits for the commit timer");
        destroyed = rig.metadata.scheduler->events;
    }
    // The destructor issues no I/O: the unflushed append is lost as a power cut would lose it.
    check(rig.metadata.scheduler->events == destroyed, "destroying an array issues no I/O");
    {
        auto crashed = rig.fork(power_cut_policy::persist_all);
        auto recovered = reopen(crashed, false);
        check(
            zone_data(*recovered, 0).size() == 2 * stripe + 512,
            "destruction without close() loses the unflushed RAM tail"
        );
    }
    rig.restart();
    {
        array_options options;
        options.commit_interval = std::chrono::milliseconds(0);
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
        array.append(0, byte_buffer(512, 31));
        const auto before = array.checkpoint_sequence();
        array.tick();
        check(array.checkpoint_sequence() == before + 1, "tick() commits a completion that waited commit_interval");
        array.tick();
        check(array.checkpoint_sequence() == before + 1, "tick() does nothing when nothing is pending");
        auto crashed = rig.fork(power_cut_policy::drop_all);
        check(zone_data(*reopen(crashed, false), 0).size() == 2 * stripe + 1024, "a timer commit is durable");
        // close(): commit and checkpoint, then the array refuses mutations; closing twice is harmless.
        array.append(0, byte_buffer(512, 33));
        const auto before_close = rig.metadata.scheduler->events;
        array.close();
        check(rig.metadata.scheduler->events > before_close, "close() commits");
        array.close();
        rejects([&] { array.append(0, byte_buffer(512, 35)); });
        check(!array.writable(), "a closed array is not writable");
        rejects_with(errc::read_only, [&] { array.begin_replacement({}); }, "a closed array refuses replacement");
        rejects_with(
            errc::read_only,
            [&] { array.begin_maintenance(stripe_maintenance_kind::scrub); },
            "a closed array refuses jobs"
        );
        check(zone_data(array, 0).size() == 2 * stripe + 1536, "a closed array still reads");
    }
    rig.restart();
    {
        auto array = reopen(rig);
        check(
            zone_data(*array, 0) ==
                [&]
                {
                    byte_buffer expected(stripe + 512, 21);
                    expected.resize(2 * stripe + 512, 23);
                    expected.resize(2 * stripe + 1024, 31);
                    expected.resize(2 * stripe + 1536, 33);
                    return expected;
                }(),
            "close() makes everything durable"
        );
        array->close();
    }
    // Poison => EIO (2.7): a failed commit fails the FLUSH, and every later request and FLUSH fails
    // with errc::io until reassembly.
    for (auto fault : {fault_kind::io_error, fault_kind::torn})
    {
        native_rig cut(rig);
        auto array = reopen(cut);
        array->append(0, byte_buffer(512, 37));
        cut.metadata.scheduler->plan = fault_plan{cut.metadata.scheduler->events, fault, 511};
        bool failed = false;
        try
        {
            array->flush();
        }
        catch (const power_cut_event&)
        {
            failed = true;
        }
        catch (const error& e)
        {
            failed = e.code == errc::io;
        }
        check(failed, "a failed commit fails the FLUSH");
        cut.metadata.scheduler->plan.reset();
        check(!array->writable(), "a failed commit poisons the array");
        rejects_with(errc::io, [&] { array->flush(); }, "a poisoned array never reports a successful FLUSH");
        rejects_with(errc::io, [&] { array->append(1, byte_buffer(512)); }, "a poisoned array refuses writes with EIO");
        rejects_with(errc::io, [&] { array->manage(1, zone_op::finish); }, "a poisoned array refuses zone commands");
        rejects_with(errc::io, [&] { array->read(0, 1); }, "a poisoned array refuses reads");
        rejects_with(errc::io, [&] { array->tick(); }, "a poisoned array refuses the timer commit");
        rejects_with(errc::io, [&] { array->close(); }, "a poisoned array cannot close cleanly");
        rejects_with(errc::io, [&] { array->create_volume("w", 1); }, "a poisoned array refuses administration");
        rejects_with(errc::io, [&] { array->grow_pool(1); }, "a poisoned array refuses growth");
        rejects_with(errc::io, [&] { array->begin_replacement({}); }, "a poisoned array refuses replacement");
        rejects_with(errc::io, [&] { (void)array->step_rebuild(1024); }, "a poisoned array refuses rebuild steps");
    }
}

namespace
{
// The independent oracle of 2.2 for one logical zone: the durable state first, then every state a
// completed or in-flight request after it produced. Within one generation each state extends the
// previous one, so the recovered zone must be a prefix of the longest state of its generation, no
// shorter than the durable state when that has the same generation.
struct zone_model
{
    struct state
    {
        std::uint64_t generation = 0;
        byte_buffer bytes;
        bool full = false;
    };

    std::vector<state> states{state{}};

    state next() const
    {
        return states.back();
    }

    void durable()
    {
        states.erase(states.begin(), states.end() - 1);
    }
};

enum class step_kind : std::uint8_t
{
    append,
    fua,
    pipeline, // four appends in flight at once through a view (S1-12a)
    flush,
    close_zone,
    finish,
    reset,
    checkpoint,    // an administrative checkpoint
    create_volume, // administration: a checkpoint of its own
    close,         // the clean shutdown: commit and checkpoint
    // S1-12b staging (F3, N1):
    tick,           // a spontaneous commit: it promises nothing, so the oracle makes nothing durable
    flush_volume,   // a FLUSH through volume "v"'s view, while other zones hold staged data (finding 1)
    flush_resealed, // a FLUSH whose first round lets a writer seal the zone's covered tail (N1c)
    sustained       // six appends with a FLUSH after every third, each resealed as above (N1a)
};

struct step
{
    step_kind kind;
    std::uint32_t zone = 0;
    std::size_t bytes = 0;
};

constexpr std::uint32_t model_zones = 3; // zone 3 stays empty for create_volume

struct volatile_cache_case
{
    raid_config config;
    std::size_t stripe = 0, capacity = 0, zone_length = 0;
    std::vector<step> steps;
    std::array<zone_model, model_zones> models;
    enum class volume_state : std::uint8_t
    {
        absent,
        in_flight,
        durable
    } volume = volume_state::absent;
    std::uint8_t fill = 0;
    // Run at the array's "flush.forced" test point (S1-12b), once, when set.
    std::shared_ptr<std::function<void()>> hook;

    void append(stripe_array& array, std::uint32_t zone, std::size_t length, bool fua = false)
    {
        auto& model = models[zone];
        auto next = model.next();
        const byte_buffer bytes(length, ++fill);
        next.bytes.insert(next.bytes.end(), bytes.begin(), bytes.end());
        next.full = next.bytes.size() == capacity;
        model.states.push_back(next);
        array.append(zone, bytes, fua);
    }

    // A FLUSH during whose first round a writer appends `length` bytes to `zone`, sealing the tail the
    // FLUSH covers into a batch newer than its drain (N1c). The FLUSH covers only what completed before it.
    void resealed_flush(stripe_array& array, std::uint32_t zone, std::size_t length)
    {
        std::vector<std::size_t> covered;
        covered.reserve(models.size());
        for (const auto& m : models)
        {
            covered.push_back(m.states.size() - 1);
        }
        *hook = [this, &array, zone, length] { append(array, zone, length); };
        array.flush();
        *hook = nullptr;
        for (std::size_t z = 0; z < models.size(); ++z)
        {
            auto& states = models[z].states;
            states.erase(states.begin(), states.begin() + static_cast<std::ptrdiff_t>(covered[z]));
        }
        if (volume == volume_state::in_flight)
        {
            volume = volume_state::durable;
        }
    }

    // FLUSH, FUA, reset, finish and every checkpoint make every earlier completion durable (2.1,
    // stripe_array's contract), not only their own zone's.
    void durable()
    {
        for (auto& m : models)
        {
            m.durable();
        }
        if (volume == volume_state::in_flight)
        {
            volume = volume_state::durable;
        }
    }

    // Runs `s` on the array and the oracle. An exception leaves the step's state in flight.
    void run(stripe_array& array, const step& s)
    {
        auto& model = models[s.zone];
        switch (s.kind)
        {
            case step_kind::append:
            case step_kind::fua:
            {
                auto next = model.next();
                const byte_buffer bytes(s.bytes, ++fill);
                next.bytes.insert(next.bytes.end(), bytes.begin(), bytes.end());
                next.full = next.bytes.size() == capacity;
                model.states.push_back(next);
                array.append(s.zone, bytes, s.kind == step_kind::fua);
                // D8: every write is FUA.
                if (s.kind == step_kind::fua || per_request_durability)
                {
                    durable();
                }
                return;
            }
            case step_kind::pipeline:
            {
                std::vector<volume_request> requests(4); // outlive the view, which completes them when unwound
                std::vector<byte_buffer> pieces;
                auto view = array.open_view();
                pieces.reserve(requests.size());
                for (auto& r : requests)
                {
                    auto next = model.next();
                    const auto& bytes = pieces.emplace_back(s.bytes / requests.size(), ++fill);
                    next.bytes.insert(next.bytes.end(), bytes.begin(), bytes.end());
                    next.full = next.bytes.size() == capacity;
                    model.states.push_back(next);
                    r.op = volume_op::append;
                    r.lba = s.zone * zone_length / 512;
                    r.data = std::span(const_cast<std::uint8_t*>(bytes.data()), bytes.size());
                    view->submit(r);
                }
                while (view->poll(true))
                {
                }
                for (const auto& r : requests)
                {
                    if (!r.result)
                    {
                        throw error(r.result.code(), r.result.message());
                    }
                }
                if (per_request_durability)
                {
                    durable();
                }
                return;
            }
            case step_kind::flush:
                array.flush();
                break;
            case step_kind::close_zone:
                array.manage(s.zone, zone_op::close);
                return;
            case step_kind::finish:
            {
                auto next = model.next();
                next.full = true;
                model.states.push_back(next);
                array.manage(s.zone, zone_op::finish);
                break;
            }
            case step_kind::reset:
                model.states.push_back({model.next().generation + 1, {}, false});
                array.manage(s.zone, zone_op::reset);
                break;
            case step_kind::checkpoint:
                array.checkpoint();
                break;
            case step_kind::create_volume:
                volume = volume_state::in_flight;
                array.create_volume("v", 1);
                break;
            case step_kind::close:
                array.close();
                break;
            case step_kind::tick:
                array.tick();
                return;
            case step_kind::flush_volume:
            {
                auto view = array.open_view("v");
                volume_request flush;
                flush.op = volume_op::flush;
                if (!view->run(flush))
                {
                    throw error(flush.result.code(), flush.result.message());
                }
                break;
            }
            case step_kind::flush_resealed:
                resealed_flush(array, s.zone, s.bytes);
                return;
            case step_kind::sustained:
                for (int i = 1; i <= 6; ++i)
                {
                    append(array, s.zone, s.bytes);
                    if (i % 3 == 0)
                    {
                        resealed_flush(array, s.zone, s.bytes);
                    }
                }
                return;
        }
        durable();
    }

    void verify(const stripe_array& array) const
    {
        const auto report = array.report_zones();
        for (std::uint32_t z = 0; z < models.size(); ++z)
        {
            const auto& states = models[z].states;
            const auto& r = report[z];
            const zone_model::state* longest = nullptr;
            bool full = false;
            for (const auto& s : states)
            {
                if (s.generation == r.generation)
                {
                    if (!longest || s.bytes.size() > longest->bytes.size())
                    {
                        longest = &s;
                    }
                    full |= s.full;
                }
            }
            check(longest != nullptr, "F3: the recovered generation is the durable one or a later one");
            const auto& durable = states.front();
            const auto visible =
                r.state == zone_state::full ? longest->bytes.size() : static_cast<std::size_t>((r.wp - r.start) * 512);
            check(visible <= longest->bytes.size(), "F3: the recovered pointer never passes a completed request");
            if (durable.generation == r.generation)
            {
                check(
                    visible >= durable.bytes.size() && (!durable.full || r.state == zone_state::full),
                    "F3: everything completed before the last durability point survives"
                );
            }
            check(r.state != zone_state::full || full, "F3: only a finished or filled zone comes back full");
            // Open and close are volatile: an open zone comes back closed, or empty (2.2).
            check(
                r.state == zone_state::full || r.state == (visible ? zone_state::closed : zone_state::empty),
                "F3: a recovered zone is never open"
            );
            byte_buffer expected(longest->bytes.begin(), longest->bytes.begin() + static_cast<std::ptrdiff_t>(visible));
            expected.resize(zone_length);
            byte_buffer zone;
            for (std::size_t at = 0; at < zone_length; at += 1_MiB) // within the read limit
            {
                const auto part =
                    array.read(r.start + at / 512, static_cast<std::uint32_t>(std::min(1_MiB, zone_length - at) / 512));
                zone.insert(zone.end(), part.begin(), part.end());
            }
            check(zone == expected, "F3: the recovered zone holds a prefix of its writes in order, then zeros");
        }
        const auto ids = array.volume_ids();
        const bool present = std::ranges::find(ids, "v") != ids.end();
        check(
            volume == volume_state::in_flight || present == (volume == volume_state::durable),
            "F3: volume creation is durable on completion and absent before it"
        );
    }
};

const std::array<std::pair<power_cut_policy, std::uint64_t>, 4> policies{{
    {power_cut_policy::drop_all, 0},
    {power_cut_policy::persist_all, 0},
    {power_cut_policy::prefix, 1},
    {power_cut_policy::random_subset, 2},
}};

constexpr std::array<fault_kind, 5> fault_kinds{
    fault_kind::crash_before,
    fault_kind::crash_after,
    fault_kind::torn,
    fault_kind::dropped,
    fault_kind::io_error
};

// Every set of at most parity() lost members, the empty set first.
std::vector<std::set<std::uint32_t>> budget_losses(const raid_config& config)
{
    std::vector<std::set<std::uint32_t>> losses{{}};
    for (std::uint32_t a = 0; a < config.members && config.parity() >= 1; ++a)
    {
        losses.push_back({a});
        for (std::uint32_t b = a + 1; b < config.members && config.parity() >= 2; ++b)
        {
            losses.push_back({a, b});
        }
    }
    return losses;
}

// The oracle without losses and under every loss within the failure budget (or one, rotating),
// read-only; then, when asked, a writable reopen that writes, flushes and scrubs.
void verify_recovery(
    native_rig& crashed,
    const volatile_cache_case& c,
    std::size_t rotation,
    bool every_loss,
    bool reopen_writable
)
{
    const auto losses = budget_losses(c.config);
    for (std::size_t i = 0; i < losses.size(); ++i)
    {
        if (!every_loss && i != 0 && i != 1 + rotation % (losses.size() - 1))
        {
            continue;
        }
        crashed.restart(losses[i]);
        stripe_array recovered(checkpoint_store::assemble(crashed.metadata.devices, false), crashed.devices);
        c.verify(recovered);
    }
    if (!reopen_writable)
    {
        return;
    }
    crashed.restart();
    auto writable = reopen(crashed);
    if (writable->report_zones()[0].state == zone_state::full)
    {
        writable->manage(0, zone_op::reset);
    }
    const auto before = writable->report_zones()[0].wp;
    writable->append(0, byte_buffer(c.stripe, 97));
    writable->flush();
    check(
        writable->read(before, static_cast<std::uint32_t>(c.stripe / 512)) == byte_buffer(c.stripe, 97),
        "F3: the recovered array accepts writes"
    );
    writable->scrub();
}

const std::array<raid_config, 4> volatile_cache_layouts{{
    {raid_layout::mirror, 2},
    {raid_layout::raid5, 3},
    {raid_layout::raid6, 4},
    {raid_layout::stripe, 3},
}};
} // namespace

// F3 (RFC 0023 10.3): volatile-cache loss over three zones (sub-stripe, multi-stripe and full-zone
// appends, FLUSH, FUA, close, reset, finish, and checkpoints taken with unflushed stripes: an
// administrative one, a volume creation and close()). Cut after every step under every power-cut
// policy and every loss within the failure budget, and at every event with every fault kind crossed
// with every policy; then a writable reopen writes and scrubs. Both pointer models run; the
// follows_data run uses the smallest checksum overlay, so commits also turn into checkpoints when the
// overlay fills. The oracle is 2.2.
void native_volatile_cache_faults(std::size_t layout)
{
    using model = memory_zoned_device::pointer_model;
    const auto config = volatile_cache_layouts.at(layout);
    std::size_t scenarios = 0;
    for (auto pointers : {model::durable_at_submit, model::follows_data})
    {
        native_rig base(config, 512, 8, pointers);
        if (pointers == model::follows_data)
        {
            // Zones of 256 stripes, whose checksums span several overlay leaves (see below).
            for (auto& media : base.media)
            {
                media = std::make_shared<zoned_media_image>(
                    media->data->identity,
                    physical_geometry{512, 512, 512, 2, 4},
                    8
                );
            }
            base.restart();
        }
        volatile_cache_case c;
        c.config = config;
        c.stripe = std::size_t{1024} * config.data_members();
        array_options options;
        if (pointers == model::follows_data)
        {
            // The smallest overlay creation accepts: at least two root paths (3.2).
            for (options.dirty_page_limit = 2;; ++options.dirty_page_limit)
            {
                native_rig probe(base);
                try
                {
                    stripe_array accepted(probe.metadata.create(), probe.devices, 4, 1024, false, options);
                    break;
                }
                catch (const error& e)
                {
                    check(e.code == errc::invalid && options.dirty_page_limit < 64, "F3: some overlay limit fits");
                }
            }
        }
        {
            stripe_array created(base.metadata.create(), base.devices, 4, 1024, false, options);
            const auto report = created.report_zones()[0];
            c.capacity = report.capacity * 512;
            c.zone_length = report.length * 512;
            created.close();
        }
        const auto s = c.stripe;
        c.steps = {
            {step_kind::append, 0, 512},
            {step_kind::append, 1, 2 * s + 512},
            {step_kind::flush},
            {step_kind::close_zone, 0},
            {step_kind::fua, 2, s / 2},
            {step_kind::close_zone, 2},
            {step_kind::append, 0, s},
            {step_kind::checkpoint},
            {step_kind::finish, 1},
            {step_kind::append, 0, s},
            {step_kind::create_volume},
            {step_kind::reset, 2},
            {step_kind::append, 2, s + 512},
            {step_kind::pipeline, 2, 2 * s + 2048},
            {step_kind::flush},
            {step_kind::close_zone, 2},
            {step_kind::append, 0, c.capacity - 2 * s - 512},
            {step_kind::append, 2, 512},
            {step_kind::reset, 0},
            {step_kind::append, 0, s + 512},
            {step_kind::close},
        };
        // A cut after every step, under every policy and every loss.
        native_rig control(base);
        std::size_t first = 0;
        std::uint64_t epochs = 0;
        {
            auto array = reopen(control);
            first = control.metadata.scheduler->events;
            const auto epoch = array->journal_layout().epoch;
            auto oracle = c;
            for (std::size_t i = 0; i < c.steps.size(); ++i)
            {
                oracle.run(*array, c.steps[i]);
                for (const auto& [policy, seed] : policies)
                {
                    auto crashed = control.fork(policy, seed + i);
                    verify_recovery(crashed, oracle, i, true, true);
                    ++scenarios;
                }
            }
            epochs = array->journal_layout().epoch - epoch;
        }
        // An administrative checkpoint, a volume creation and close() start an epoch each; the small
        // overlay adds checkpoints of its own.
        check(
            pointers == model::durable_at_submit ? epochs >= 3 : epochs > 3,
            "F3: the run commits through checkpoints, and the small overlay forces more"
        );
        // A cut at every event of the run, crossed with every policy; the fault kind rotates with the
        // event (crossing every kind too made the four layouts cost minutes).
        const auto events = control.metadata.scheduler->events;
        for (auto point = first; point < events; ++point)
        {
            native_rig cut(base);
            auto oracle = c;
            {
                auto array = reopen(cut);
                cut.metadata.scheduler->plan = fault_plan{point, fault_kinds[point % fault_kinds.size()], 511};
                try
                {
                    for (const auto& st : c.steps)
                    {
                        oracle.run(*array, st);
                    }
                }
                catch (const power_cut_event&)
                {
                }
                catch (const error& e)
                {
                    check(e.code == errc::io, "F3: an injected fault fails with errc::io");
                }
            }
            for (std::size_t p = 0; p < policies.size(); ++p)
            {
                const auto& [policy, seed] = policies[p];
                auto crashed = cut.fork(policy, seed + point);
                // The writable reopen rotates over the policies: it is the expensive part.
                verify_recovery(crashed, oracle, point + p, false, (point + p) % policies.size() == 0);
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " volatile-cache loss scenarios\n";
}
} // namespace tau::shora::test

namespace tau::shora::test
{
// F3 over simulated queues (S1-12a review): writes of more than 2 MiB per member, so each member run goes
// out in two pieces that the seeded queues reorder, two writes in flight on one zone, and a FLUSH from a
// second view between them, which covers neither. A cut at every event under every policy; the oracle is
// 2.2: the zone holds a prefix of the writes in admission order, at least what the last FLUSH covered.
void native_volatile_cache_pipeline()
{
    const raid_config config{raid_layout::stripe, 2};
    native_rig base(config);
    for (auto& media : base.media)
    {
        // 4 MiB zones: three logical ones and two spares.
        media = std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 8192, 8192, 0, 0}, 5);
    }
    base.restart();
    volatile_cache_case c;
    c.config = config;
    c.stripe = std::size_t{4096} * config.data_members();
    {
        stripe_array created(base.metadata.create(), base.devices, 3, 4096);
        const auto report = created.report_zones()[0];
        c.capacity = report.capacity * 512;
        c.zone_length = report.length * 512;
        created.close();
    }
    const byte_buffer first(4_MiB + 8_KiB + 512, 41); // two pieces per member
    const byte_buffer second(1_MiB, 42);
    auto run = [&](stripe_array& array, volatile_cache_case& oracle)
    {
        std::array<volume_request, 2> writes; // outlives the views, which complete them when unwound
        auto writer = array.open_view();
        auto flusher = array.open_view();
        auto& model = oracle.models[0];
        for (std::size_t i = 0; i < writes.size(); ++i)
        {
            const auto& bytes = i == 0 ? first : second;
            auto next = model.next();
            next.bytes.insert(next.bytes.end(), bytes.begin(), bytes.end());
            model.states.push_back(next);
            writes[i].op = volume_op::append;
            writes[i].data = std::span(const_cast<std::uint8_t*>(bytes.data()), bytes.size());
            writer->submit(writes[i]);
            if (i == 0)
            {
                // Covers only what completed before it: not the write in flight.
                volume_request flush;
                flush.op = volume_op::flush;
                if (!flusher->run(flush))
                {
                    throw error(flush.result.code(), flush.result.message());
                }
            }
        }
        while (writer->poll(true))
        {
        }
        for (const auto& w : writes)
        {
            if (!w.result)
            {
                throw error(w.result.code(), w.result.message());
            }
        }
        volume_request flush;
        flush.op = volume_op::flush;
        if (!flusher->run(flush))
        {
            throw error(flush.result.code(), flush.result.message());
        }
        oracle.durable();
    };
    auto open = [&](native_rig& rig, std::uint64_t seed)
    {
        array_options options;
        options.io = std::make_shared<io::engine>(io::backend::simulated, seed);
        return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
    };
    std::size_t scenarios = 0;
    for (std::uint64_t seed = 1; seed <= 6; ++seed)
    {
        native_rig control(base);
        std::size_t start = 0;
        {
            auto array = open(control, seed);
            start = control.metadata.scheduler->events;
            auto oracle = c;
            run(*array, oracle);
            auto crashed = control.fork(power_cut_policy::drop_all);
            verify_recovery(crashed, oracle, 0, true, true);
        }
        const auto events = control.metadata.scheduler->events;
        for (auto point = start; point < events; ++point)
        {
            native_rig cut(base);
            auto oracle = c;
            {
                auto array = open(cut, seed);
                cut.metadata.scheduler->plan = fault_plan{point, fault_kinds[point % fault_kinds.size()], 511};
                try
                {
                    run(*array, oracle);
                }
                catch (const power_cut_event&)
                {
                }
                catch (const error& e)
                {
                    check(e.code == errc::io, "F3 pipeline: an injected fault fails with errc::io");
                }
            }
            for (std::size_t p = 0; p < policies.size(); ++p)
            {
                const auto& [policy, policy_seed] = policies[p];
                auto crashed = cut.fork(policy, policy_seed + point);
                verify_recovery(crashed, oracle, point + p, false, (point + p) % policies.size() == 0);
                ++scenarios;
            }
        }
    }
    std::cout << "  " << scenarios << " pipelined volatile-cache loss scenarios\n";
}

// F3 staging cases (RFC 0023 S1-12b, N1): staged batches under the volatile-cache oracle. A spontaneous
// commit with staged data, then a FLUSH; a FLUSH through one volume with staged data in other zones; a reset
// that drops a batch never submitted, then a FLUSH; FLUSH-covered tail bytes sealed into a newer batch after
// the drain; a sustained writer with a FLUSH every three writes; and a batch written because it reached
// zone_batch_bytes. A cut after every step under every policy and loss, and at every event; the control run
// also checks that no FLUSH took more than two rounds for a zone and that the dropped batch was never written.
void native_volatile_cache_staging(std::size_t layout)
{
    if constexpr (per_request_durability)
    {
        return; // D8: nothing is staged
    }
    const auto config = volatile_cache_layouts.at(layout);
    native_rig base(config, 512, 8);
    volatile_cache_case c;
    c.config = config;
    c.stripe = std::size_t{1024} * config.data_members();
    const auto s = c.stripe;
    {
        stripe_array created(base.metadata.create(), base.devices, 4, 1024);
        const auto report = created.report_zones()[0];
        c.capacity = report.capacity * 512;
        c.zone_length = report.length * 512;
        created.close();
    }
    // At most two zones open at once (the rig's logical open limit).
    c.steps = {
        {step_kind::append, 0, 2 * s + 512},
        {step_kind::tick},
        {step_kind::flush},
        {step_kind::close_zone, 0},
        {step_kind::append, 1, s + 512},
        {step_kind::create_volume},
        {step_kind::append, 1, 2 * s},
        {step_kind::flush_volume},
        {step_kind::close_zone, 1},
        {step_kind::append, 2, s + 512},
        {step_kind::reset, 2},
        {step_kind::flush},
        {step_kind::append, 0, 2 * s}, // with the 512-byte tail: two stripes staged, the tail kept
        {step_kind::flush_resealed, 0, s},
        {step_kind::close_zone, 0},
        {step_kind::sustained, 1, s / 2 + 512},
        {step_kind::close_zone, 1},
        {step_kind::append, 2, 3 * s},
        {step_kind::close},
    };
    auto open = [&](native_rig& rig, volatile_cache_case& oracle)
    {
        oracle.hook = std::make_shared<std::function<void()>>();
        array_options options;
        options.commit_interval = std::chrono::milliseconds(0); // tick() commits at once
        options.staging_interval = std::chrono::hours(1);       // and never writes a batch itself
        options.zone_batch_bytes = 3 * s;
        options.test_hook = [hook = oracle.hook](const char* point, std::uint64_t)
        {
            if (std::string_view(point) == "flush.forced" && *hook)
            {
                const auto run = std::move(*hook);
                *hook = nullptr;
                run();
            }
            return false;
        };
        return std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
    };
    std::size_t scenarios = 0;
    native_rig control(base);
    std::size_t first = 0;
    {
        auto oracle = c;
        auto array = open(control, oracle);
        first = control.metadata.scheduler->events;
        for (std::size_t i = 0; i < c.steps.size(); ++i)
        {
            const auto before = array->concurrency_stats();
            oracle.run(*array, c.steps[i]);
            const auto after = array->concurrency_stats();
            if (c.steps[i].kind == step_kind::reset)
            {
                check(after.batches == before.batches, "F3 staging: a reset drops the staged batch unwritten (N1b)");
            }
            if (c.steps[i].kind == step_kind::flush_resealed)
            {
                check(after.flush_rounds == 2, "F3 staging: a resealed covered tail takes a second round (N1c)");
            }
            if (c.steps[i].kind == step_kind::tick)
            {
                check(after.batches == before.batches, "F3 staging: a spontaneous commit writes no staged batch");
            }
            for (const auto& [policy, seed] : policies)
            {
                auto crashed = control.fork(policy, seed + i);
                verify_recovery(crashed, oracle, i, true, i % 4 == 0);
                ++scenarios;
            }
        }
        const auto stats = array->concurrency_stats();
        std::cout << "  " << stats.staged << " staged requests, " << stats.batches << " batches (" << stats.forced
                  << " forced), FLUSH rounds at most " << stats.flush_rounds << ", per zone " << stats.flush_zone_rounds
                  << '\n';
        check(stats.flush_zone_rounds == 2, "F3 staging: no FLUSH took more than two rounds for a zone (N1)");
        check(stats.batches > stats.forced, "F3 staging: a batch is also written when it reaches its size");
    }
    const auto events = control.metadata.scheduler->events;
    for (auto point = first; point < events; ++point)
    {
        native_rig cut(base);
        auto oracle = c;
        {
            auto array = open(cut, oracle);
            cut.metadata.scheduler->plan = fault_plan{point, fault_kinds[point % fault_kinds.size()], 511};
            try
            {
                for (const auto& st : c.steps)
                {
                    oracle.run(*array, st);
                }
            }
            catch (const power_cut_event&)
            {
            }
            catch (const error& e)
            {
                check(e.code == errc::io, "F3 staging: an injected fault fails with errc::io");
            }
        }
        for (std::size_t p = 0; p < policies.size(); ++p)
        {
            const auto& [policy, seed] = policies[p];
            auto crashed = cut.fork(policy, seed + point);
            verify_recovery(crashed, oracle, point + p, false, (point + p) % policies.size() == 0);
            ++scenarios;
        }
    }
    std::cout << "  " << scenarios << " staging volatile-cache loss scenarios\n";
}

// The staging timer and queue_depth for batches (RFC 0023 5.2 step 3, 7.3; S1-12b part b). A staged batch
// that nothing forces is written once staging_interval has passed, by tick() in inline mode and by the commit
// thread in threaded mode, and the next spontaneous commit makes it durable without any FLUSH. A FLUSH over
// more zones than queue_depth never has more member writes in flight per member than queue_depth: a batch
// keeps the slots of the requests it holds, so admission writes staged batches before it exceeds them.
void native_staging_timer()
{
    if constexpr (per_request_durability)
    {
        return; // nothing is staged
    }
    const raid_config config{raid_layout::stripe, 2};
    auto rig_with = [&](std::uint32_t zones)
    {
        native_rig rig(config);
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            rig.media[i] = std::make_shared<zoned_media_image>(
                "disk-" + std::to_string(i),
                physical_geometry{512, 4096, 4096, 0, 0},
                zones
            );
        }
        rig.restart();
        return rig;
    };
    auto durable_bytes = [](const native_rig& rig, std::uint32_t zone)
    {
        // Under the simulator's lock, so a commit thread's I/O never crosses the cut.
        auto crashed = [&]
        {
            const std::scoped_lock frozen(rig.metadata.scheduler->mutex);
            return rig.fork(power_cut_policy::drop_all);
        }();
        stripe_array recovered(checkpoint_store::assemble(crashed.metadata.devices, false), crashed.devices);
        return zone_data(recovered, zone);
    };
    using clock = std::chrono::steady_clock;
    constexpr auto interval = std::chrono::milliseconds(50);
    // Inline: a tick() before the interval leaves the batch staged; the first one after it writes the batch
    // and commits it.
    {
        auto rig = rig_with(4);
        array_options options;
        options.commit_interval = std::chrono::milliseconds(0);
        options.staging_interval = interval;
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024, false, options);
        const byte_buffer bytes(2 * array.stripe_bytes() + 512, 5);
        const auto staged_at = clock::now();
        array.append(0, bytes);
        array.tick();
        if (clock::now() - staged_at < interval)
        {
            check(array.concurrency_stats().timed == 0, "a tick() before the interval leaves the batch staged");
        }
        check(durable_bytes(rig, 0).empty(), "the batch is not durable");
        std::this_thread::sleep_for(interval);
        array.tick();
        check(array.concurrency_stats().timed == 1, "tick() writes a batch staged longer than the interval");
        check(durable_bytes(rig, 0) == bytes, "and its commit makes it durable without a FLUSH");
    }
    // Threaded: the commit thread writes it after at least one interval and within about two (1 s allows for
    // slow runners), then commits it within commit_interval.
    {
        auto rig = rig_with(4);
        array_options options;
        options.threads = 1;
        options.commit_interval = std::chrono::milliseconds(20);
        options.staging_interval = interval;
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024, false, options);
        const byte_buffer bytes(2 * array.stripe_bytes() + 512, 7);
        const auto staged_at = clock::now();
        array.append(0, bytes);
        auto written = clock::time_point::max();
        while (written == clock::time_point::max() && clock::now() - staged_at < std::chrono::seconds(10))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (array.concurrency_stats().timed == 1)
            {
                written = clock::now();
            }
        }
        const auto waited = written - staged_at;
        std::cout << "  the commit thread wrote the batch after "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(waited).count() << " ms (interval "
                  << interval.count() << " ms)\n";
        check(waited >= interval && waited <= std::chrono::seconds(1), "the timer writes the batch on time");
        bool durable = false;
        for (int i = 0; i < 500 && !durable; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            durable = durable_bytes(rig, 0) == bytes;
        }
        check(durable, "the commit thread commits it without a FLUSH");
    }
    // queue_depth bounds a FLUSH over twelve zones of staged batches (7.3).
    {
        constexpr std::uint32_t zones = 12;
        auto rig = rig_with(zones + 2);
        array_options options;
        options.queue_depth = 4;
        stripe_array array(rig.metadata.create(), rig.devices, zones, 1024, false, options);
        const byte_buffer bytes(4 * array.stripe_bytes(), 9);
        for (std::uint32_t zone = 0; zone < zones; ++zone)
        {
            array.append(zone, bytes);
        }
        array.flush();
        const auto stats = array.concurrency_stats();
        std::cout << "  " << stats.batches << " batches, at most " << stats.peak_member_writes
                  << " member writes per member in flight (queue_depth 4)\n";
        check(stats.batches >= zones && stats.peak_member_writes <= 4, "batch pieces stay within queue_depth");
        for (std::uint32_t zone = 0; zone < zones; ++zone)
        {
            check(durable_bytes(rig, zone) == bytes, "every staged zone is durable after the FLUSH");
        }
    }
}
} // namespace tau::shora::test
