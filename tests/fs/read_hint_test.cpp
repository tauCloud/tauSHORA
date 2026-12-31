#include <tau/shora/fs/jobs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using select = shora_fs::selection;
using namespace std::chrono_literals;
constexpr auto page = 4_KiB, unit = 64_KiB;

array_options threaded()
{
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    options.stripe_cache_bytes = 2 * unit;
    options.readahead_streams = 0;
    return options;
}

struct fixture
{
    v9_rig rig;
    std::unique_ptr<stripe_array> array;
    std::unique_ptr<shora_fs> mount;
    std::uint64_t ino;

    explicit fixture(
        array_options options = threaded(),
        raid_layout layout = raid_layout::raid10,
        std::uint32_t block = 4096,
        std::uint32_t version = 3,
        const byte_buffer& data = byte_buffer(512_KiB, 13),
        std::uint32_t shard = unit
    )
        : rig({layout, 4}, 16, 64_MiB, {block, 256_KiB / block, 256_KiB / block, 0, 0})
        , array(rig.create(12, shard, std::move(options)))
    {
        array->create_volume("files", 10);
        mount = std::make_unique<shora_fs>(*array, "files", mode::format, 384, version);
        mount->configure_cache(0, false);
        ino = mount->create("file").ino;
        mount->write(ino, 0, data);
        mount->sync();
    }

    std::function<void()> hint(std::uint64_t offset = 0) const
    {
        return mount->prepare_read_hint(ino, offset, page);
    }
};

void eligibility()
{
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        fixture r(threaded(), layout, layout == raid_layout::raid5 ? 512 : 4096);
        auto& fs = *r.mount;
        const auto initial = r.array->read_stats();
        const auto attrs = require_value(fs.stat(r.ino), errc::invalid, "missing file").attrs;
        check(
            !fs.prepare_read_hint(r.ino, 0, 1) && !fs.prepare_read_hint(r.ino, 0, 2 * page) && !r.hint(1)
                && !r.hint(UINT64_MAX - page + 1) && !r.hint(512_KiB) && !fs.prepare_read_hint(1, 0, page)
                && !fs.prepare_read_hint(99, 0, page),
            "invalid or partial read qualified"
        );
        auto warm = r.hint(unit + page);
        check(warm && r.array->read_stats().member_reads == initial.member_reads, "preparation read data");
        warm();
        const auto done = r.array->read_stats();
        check(
            done.member_reads == initial.member_reads + 1 && done.prefetched == initial.prefetched + 1 && !r.hint(unit)
                && require_value(fs.stat(r.ino), errc::invalid, "missing file").attrs == attrs
                && fs.cache_stats().misses == 0,
            "hint warms exactly one shard with no file access"
        );
        check(
            fs.read(r.ino, unit + page, page) == byte_buffer(page, 13)
                && r.array->read_stats().member_reads == done.member_reads
                && r.array->read_stats().cache_hits == done.cache_hits + 1 && fs.tree_stats().payload_read == unit,
            "real demand validates the full checkpoint and reuses the verified shard"
        );
        fs.truncate(r.ino, 3 * page + 1);
        fs.truncate(r.ino, 2 * unit);
        check(!r.hint(3 * page) && !r.hint(4 * page), "partial prefix or hole qualified");
        const auto tail = fs.create("shift").ino;
        fs.write(tail, 0, byte_buffer(page, 7));
        const auto shifted = fs.create("shifted").ino;
        fs.write(shifted, 0, byte_buffer(512_KiB, 23));
        fs.sync();
        auto fill = fs.prepare_read_hint(shifted, unit, page);
        const auto prior = r.array->read_stats().member_reads;
        check(static_cast<bool>(fill), "shifted extent lost its hint");
        fill();
        check(
            fs.read(shifted, unit, page) == byte_buffer(page, 23) && r.array->read_stats().member_reads == prior + 1,
            "shifted long run crossed a shard"
        );
    }
    auto options = threaded();
    options.stripe_cache_bytes = 0;
    check(!fixture(options).hint(), "disabled stripe cache accepted hint");
    options = threaded();
    options.read_inflight_bytes = unit - 1;
    check(!fixture(options).hint(), "insufficient budget accepted hint");
    check(!fixture(array_options{}).hint(), "serialized adapter accepted hint");
    check(!fixture(threaded(), raid_layout::raid10, 4096, 2).hint(), "legacy format accepted hint");
}

// Two short, logically disjoint runs share one physical shard. The
// first interval also crosses a stripe. Hold it while the second reader
// fills its private shard and joins the first reader on the shared one.
void crossing()
{
    std::promise<void> started;
    std::promise<void> joined;
    std::promise<void> release;
    auto go = release.get_future();
    std::atomic<bool> armed{};
    auto options = threaded();
    options.retain_single_shards = true;
    options.stripe_cache_bytes = options.read_inflight_bytes = 3 * unit;
    options.test_hook = [&](const char* point, auto)
    {
        if (std::string_view(point) == "read.issued" && armed.exchange(false))
        {
            started.set_value();
            go.wait_for(10s);
        }
        if (std::string_view(point) == "read.join")
        {
            joined.set_value();
        }
        return false;
    };
    // Format 4 still omits checkpoints for short crossing runs.
    fixture r(options, raid_layout::raid10, 4096, 4);
    auto& fs = *r.mount;
    fs.write(fs.create("prefix").ino, 0, byte_buffer(unit + page, 3));
    const auto ino = fs.create("cross").ino;
    fs.write(ino, 0, byte_buffer(unit, 11));
    fs.sync();
    check(!fs.prepare_read_hint(ino, 0, page), "hint crossed the sealed end");
    fs.write(ino, 2 * unit, byte_buffer(unit, 12));
    fs.write(fs.create("seal").ino, 0, byte_buffer(unit - page, 7));
    fs.sync();
    const auto before = r.array->read_stats();
    auto a = fs.prepare_read_hint(ino, 0, page);
    auto b = fs.prepare_read_hint(ino, 2 * unit, page);
    check(a && b, "missing crossing hint");
    armed = true;
    auto first = std::async(std::launch::async, std::move(a));
    check(started.get_future().wait_for(5s) == std::future_status::ready, "missing first fill");
    auto second = std::async(std::launch::async, std::move(b));
    const auto waiting = joined.get_future().wait_for(5s) == std::future_status::ready;
    const auto during = r.array->read_stats();
    release.set_value();
    first.get();
    second.get();
    check(waiting && during.member_reads == before.member_reads + 1, "overlap stalled or duplicated the shared key");
    for (auto at : {0 * page, page, unit - page, 2 * unit, 2 * unit + page})
    {
        check(
            !fs.prepare_read_hint(ino, at, page) && fs.read(ino, at, page) == byte_buffer(page, at < unit ? 11 : 12),
            "lost a crossing neighbour"
        );
    }
    const auto after = r.array->read_stats();
    check(
        after.member_reads == before.member_reads + 3 && after.prefetched == before.prefetched + 3
            && after.cached_bytes == 3 * unit,
        "crossing hint admission"
    );
    {
        auto restart = r.rig.fork(power_cut_policy::drop_all);
        auto array = restart.open(true, threaded());
        shora_fs cold(*array, "files", mode::mount);
        // Both copies of one shard fail. The other member's verified
        // result must survive and the failed slot must be reusable.
        const auto prior = array->read_stats();
        restart.simulated[0]->data.fail_reads = restart.simulated[2]->data.fail_reads = true;
        cold.prepare_read_hint(ino, 0, page)();
        const auto partial = array->read_stats();
        check(
            partial.prefetched == prior.prefetched + 1 && partial.member_reads == prior.member_reads + 2
                && partial.degraded == prior.degraded,
            "crossing hint reconstructed or cached an error"
        );
        restart.simulated[0]->data.fail_reads = restart.simulated[2]->data.fail_reads = false;
        cold.prepare_read_hint(ino, 0, page)();
        check(
            cold.read(ino, 0, page) == byte_buffer(page, 11)
                && array->read_stats().member_reads == partial.member_reads + 1,
            "crossing retry reissued the good shard"
        );
    }
    for (bool cache : {false, true})
    {
        auto limited = threaded();
        (cache ? limited.stripe_cache_bytes : limited.read_inflight_bytes) = 2 * unit - 1;
        auto restart = r.rig.fork(power_cut_policy::drop_all);
        auto array = restart.open(true, limited);
        shora_fs cold(*array, "files", mode::mount);
        check(
            !cold.prepare_read_hint(ino, 0, page) && cold.read(ino, 0, page) == byte_buffer(page, 11),
            "insufficient multi-shard budget"
        );
    }
}

void small_shards()
{
    auto options = threaded();
    options.retain_single_shards = true;
    options.stripe_cache_bytes = options.read_inflight_bytes = unit;
    fixture r(options, raid_layout::raid10, 4096, 3, byte_buffer(512_KiB, 13), page);
    const auto before = r.array->read_stats();
    auto fill = r.hint();
    check(static_cast<bool>(fill), "small shards rejected");
    fill();
    const auto done = r.array->read_stats();
    check(
        done.prefetched == before.prefetched + 16 && done.member_reads == before.member_reads + 2,
        "expected two coalesced eight-stripe runs"
    );
    check(
        r.mount->read(r.ino, 0, page) == byte_buffer(page, 13)
            && r.mount->read(r.ino, page, page) == byte_buffer(page, 13)
            && r.array->read_stats().member_reads == done.member_reads,
        "short demand discarded whole shards"
    );
}

// The new LBA, shift and intermediate proofs must switch together.
void move_cuts(const v9_rig& image, std::uint64_t ino, const byte_buffer& data)
{
    const auto move = [&](v9_rig& rig, std::optional<fault_plan> fault)
    {
        auto array = rig.open();
        shora_fs fs(*array, "files", mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        const auto start = scheduler.events;
        if (fault)
        {
            fault->event += start;
            scheduler.plan = fault;
        }
        check(fs.collect() && fs.stats().relocated == data.size(), "missing shifted evacuation");
        fs.sync();
        return scheduler.events - start;
    };
    v9_rig control(image);
    const auto events = move(control, {});
    check(events > 0, "empty relocation trace");
    for (auto kind : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t i = 0; i < events; ++i)
        {
            v9_rig live(image);
            try
            {
                move(live, fault_plan{i, kind, 511});
                check(false, "missed relocation cut");
            }
            catch (const power_cut_event&)
            {
                auto restart = live.fork(power_cut_policy::random_subset, i + 1);
                auto array = restart.open(false);
                shora_fs fs(*array, "files", mode::check);
                check(fs.read(ino, 0, data.size()) == data, "mixed proofs after interrupted relocation");
            }
        }
    }
}

void moved_proofs(unsigned version)
{
    fixture r(threaded(), raid_layout::raid10, 4096, version);
    auto& fs = *r.mount;
    fs.write(fs.create("prefix").ino, 0, byte_buffer(page, 17));
    const auto ino = fs.create("shifted").ino;
    byte_buffer data(384_KiB);
    for (std::size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::uint8_t>(i / page);
    }
    fs.write(ino, 0, data);
    fs.sync();
    check(
        fs.stats().written == 512_KiB + page + data.size() && fs.stats().written == fs.stats().live,
        "alignment consumed append space"
    );
    auto stale = fs.prepare_read_hint(ino, unit, page);
    check(static_cast<bool>(stale), "missing pre-move hint");
    fs.unlink("prefix");
    fs.sync();
    move_cuts(r.rig.fork(power_cut_policy::drop_all), ino, data);
    check(fs.collect() && fs.stats().relocated == data.size(), "shifted GC did not run");
    const auto before = r.array->read_stats().member_reads;
    stale();
    check(r.array->read_stats().member_reads == before, "late hint crossed a reset");
    fs.sync();
    auto restart = r.rig.fork(power_cut_policy::drop_all);
    auto array = restart.open(true, threaded());
    shora_fs cold(*array, "files", mode::mount);
    const auto prior = array->read_stats().member_reads;
    check(
        cold.read(ino, unit, page) == byte_buffer(page, 16) && array->read_stats().member_reads == prior + 1,
        "GC lost physical interval alignment"
    );
    check(cold.read(ino, 0, data.size()) == data, "relocated proofs changed data");
}

void overlays()
{
    fixture r;
    auto& fs = *r.mount;
    cache_rig tier(17);
    tier.cache->enable_random_fills();
    fs.configure_cache(page, true, tier.cache);
    fs.cache_file(r.ino, select::pin, 0, page);
    check(!r.hint() && fs.cache_stats().pinned_bytes == page, "manual pin ignored");
    check(fs.read(r.ino, unit, page) == byte_buffer(page, 13), "cold T1 read");
    const auto prior = fs.tier_stats();
    check(
        prior.writes >= 1 && !r.hint(unit) && fs.tier_stats().eligible == prior.eligible
            && fs.read(r.ino, unit, page) == byte_buffer(page, 13)
            && fs.tier_stats().eligible_hits == prior.eligible_hits + 1,
        "T1 candidate was bypassed or counted early"
    );
    fs.cache_file(r.ino, select::drop);
    check(static_cast<bool>(r.hint(unit)), "drop retained a file candidate");
    fs.configure_cache(page, false);
    fs.cache_file(r.ino, select::prefetch, 2 * unit, page);
    check(!r.hint(2 * unit), "manual prefetch ignored");
    auto stale = r.hint();
    check(static_cast<bool>(stale), "missing stale hint");
    if (!per_request_durability)
    {
        auto scratch = std::make_shared<memory_device>(
            std::make_shared<media_image>("scratch", 1_MiB),
            std::make_shared<simulation_scheduler>()
        );
        fs.enable_staging(scratch);
        fs.enable_append_batching(true);
    }
    fs.write(r.ino, 0, byte_buffer(page, 19));
    stale();
    check(
        (per_request_durability || !r.hint()) && fs.read(r.ino, 0, page) == byte_buffer(page, 19),
        "staged update hidden by hint"
    );
    fs.sync();
    auto old = r.hint(3 * unit);
    check(static_cast<bool>(old), "missing append hint");
    fs.write(r.ino, 2 * unit, byte_buffer(2 * unit, 29));
    old();
    check(
        (per_request_durability || !r.hint(3 * unit)) && fs.read(r.ino, 3 * unit, page) == byte_buffer(page, 29),
        "pending window hidden"
    );
    fs.sync();
    auto removed = r.hint(5 * unit);
    check(static_cast<bool>(removed), "missing unlink hint");
    fs.unlink("file");
    const auto other = fs.create("file").ino;
    fs.write(other, 0, byte_buffer(512_KiB, 33));
    removed();
    rejects([&] { fs.read(r.ino, 5 * unit, page); });
    check(fs.read(other, 5 * unit, page) == byte_buffer(page, 33), "replacement inherited stale bytes");
}

void faults()
{
    enum class failure
    {
        none,
        io,
        memory,
        cut
    };
    failure fail = failure::none;
    auto options = threaded();
    options.read_inflight_bytes = unit;
    options.test_hook = [&](const char* point, auto)
    {
        if (std::string_view(point) == "read.issued")
        {
            switch (std::exchange(fail, failure::none))
            {
                case failure::none:
                    break;
                case failure::io:
                    throw error(errc::io, "injected read error");
                case failure::memory:
                    throw std::bad_alloc();
                case failure::cut:
                    throw power_cut_event();
            }
        }
        return false;
    };
    fixture r(options);
    for (auto e : {failure::io, failure::memory})
    {
        fail = e;
        r.hint()();
        check(
            fail == failure::none && !r.array->read_stats().prefetched
                && r.mount->read(r.ino, 0, page) == byte_buffer(page, 13),
            "failed hint affected demand"
        );
    }
    r.hint()();
    check(r.array->read_stats().prefetched == 1, "hint budget leaked on failure");
    fail = failure::cut;
    try
    {
        r.hint(unit)();
        check(false, "power loss was swallowed");
    }
    catch (const power_cut_event&)
    {
    }
    auto restart = r.rig.fork(power_cut_policy::drop_all);
    auto array = restart.open();
    shora_fs fs(*array, "files", mode::check);
    check(
        !fs.prepare_read_hint(r.ino, unit, page) && fs.read(r.ino, unit, page) == byte_buffer(page, 13),
        "cut changed stable data"
    );
}

void damaged_shard(bool recoverable)
{
    fixture r;
    auto warm = r.hint();
    // Flip the same byte in each data unit. Leave the mirror intact
    // for recovery, then repeat with both copies unavailable.
    for (std::size_t i = 0; i < (recoverable ? 2U : 4U); ++i)
    {
        for (const auto& [index, frame] : r.rig.media[i]->pages)
        {
            if (index % (unit / page) == 0)
            {
                frame->front() ^= 1;
            }
        }
    }
    warm();
    auto stats = r.array->read_stats();
    check(!stats.prefetched && !stats.degraded, "hint accepted or reconstructed damaged bytes");
    if (recoverable)
    {
        check(
            r.mount->read(r.ino, 0, page) == byte_buffer(page, 13)
                && r.array->read_stats().member_reads == stats.member_reads + 1,
            "demand lost mirror recovery"
        );
    }
    else
    {
        rejects([&] { r.mount->read(r.ino, 0, page); });
    }
}

void invalid_proof(unsigned version, bool retain = false)
{
    auto options = threaded();
    options.retain_read_hints = retain;
    fixture r(options, raid_layout::raid10, 4096, version);
    r.mount.reset();
    // Preserve both native data and its CRC. Modify only a file checksum
    // checkpoint, with the metadata slot's outer checksum recomputed.
    constexpr std::uint64_t slot = 3;
    std::array<paged_index::index_change, 2> changes{};
    byte_buffer raw;
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto key = slot * 2 + i;
        const auto half = require_value(r.array->index_get("fs/files", key), errc::corrupt, "missing slot");
        raw.insert(raw.end(), half.begin(), half.end());
        changes[i] = {key, half};
    }
    check(raw.front() == 6, "expected a checkpoint record");
    raw[10] ^= 1;
    for (unsigned i = 0; i < 4; ++i)
    {
        raw[60 + i] = static_cast<std::uint8_t>(slot >> (8 * i));
    }
    const auto crc = crc32c(raw);
    for (unsigned i = 0; i < 4; ++i)
    {
        raw[60 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
    }
    for (unsigned i = 0; i < 2; ++i)
    {
        std::ranges::copy(
            std::span(raw).subspan(i * 32ULL, 32),
            require_value(changes[i].value, errc::corrupt, "missing half").begin()
        );
    }
    r.array->index_apply("files", "fs/files", changes, {}, r.array->acquire_volume("files"));
    r.mount = std::make_unique<shora_fs>(*r.array, "files", mode::mount);
    r.hint()();
    rejects([&] { r.mount->read(r.ino, 0, page); });
    check(
        r.array->read_stats().cache_hits == 1 && !r.mount->cache_stats().resident_bytes,
        "native hit bypassed file proof"
    );
}

void job_changes()
{
    fixture r;
    auto& fs = *r.mount;
    auto old = r.hint();
    fs.grow(13, 384);
    old();
    check(fs.read(r.ino, 0, page) == byte_buffer(page, 13), "growth invalidated hint");
    old = r.hint(unit);
    fs_jobs jobs(fs);
    jobs.begin_scrub();
    check(!r.hint(unit), "scrub accepted hint");
    old();
    jobs.cancel_scrub();
    r.rig.add_replacement(0);
    old = r.hint(2 * unit);
    jobs.begin_replacement(r.rig.replacements);
    check(!r.hint(3 * unit), "enrollment accepted hint");
    for (unsigned i = 0; !jobs.step(); ++i)
    {
        check(i < 128, "replacement did not finish");
    }
    auto before = r.array->read_stats();
    old();
    check(
        r.array->read_stats().member_reads == before.member_reads
            && fs.read(r.ino, 2 * unit, page) == byte_buffer(page, 13),
        "hint crossed membership epoch"
    );
}

byte_buffer numbered_pages()
{
    byte_buffer bytes(512_KiB);
    for (std::size_t i = 0; i < bytes.size(); i += page)
    {
        std::fill_n(bytes.data() + i, page, static_cast<std::uint8_t>(i / page + 1));
    }
    return bytes;
}

// Pause a fill after the native snapshot, before member I/O. The
// only unlocked work is the returned task. The file read always runs
// against the model at the second admission.
enum class change
{
    overwrite,
    truncate,
    relocate,
    replace
};

void race(unsigned version, change action)
{
    std::promise<void> started;
    std::promise<void> release;
    auto go = release.get_future();
    std::atomic<bool> armed{};
    auto options = threaded();
    options.retain_single_shards = true;
    options.test_hook = [&](const char* point, auto)
    {
        if (std::string_view(point) == "read.issued" && armed.exchange(false))
        {
            started.set_value();
            go.wait_for(30s);
        }
        return false;
    };
    const auto original = numbered_pages();
    fixture r(options, raid_layout::raid10, 4096, version, original);
    auto& fs = *r.mount;
    const auto ino = r.ino;
    auto model = original;
    std::uint64_t point = 0;
    std::uint64_t keep = 0;
    if (version == 4)
    {
        point = fs.sample(1).id;
        keep = fs.keep(point, ino).kept.value().id;
    }
    fs.configure_cache(2 * page, false);
    constexpr auto at = 4 * unit;
    auto delayed = r.hint(6 * unit);
    auto task = r.hint(at);
    check(task && delayed, "live file ineligible with a history point");
    armed = true;
    auto pending = std::async(std::launch::async, std::move(task));
    check(started.get_future().wait_for(10s) == std::future_status::ready, "read did not take a snapshot");
    const bool replace = action == change::replace;
    if (action == change::overwrite || action == change::truncate)
    {
        if (action == change::overwrite)
        {
            fs.write(ino, at, byte_buffer(page, 42));
            std::fill_n(model.begin() + at, page, 42);
        }
        else
        {
            fs.truncate(ino, at + 19);
            model.resize(at + 19);
        }
        fs.cache_file(ino, select::pin, at, std::min(page, model.size() - at));
        release.set_value();
        pending.get();
        check(!r.hint(at) && fs.cache_stats().pinned_bytes == page, "missed pin during unlocked fill");
    }
    else
    {
        const auto bands = r.array->zone_bands();
        std::promise<void> entering;
        if (replace)
        {
            r.rig.add_replacement(0);
        }
        auto job = std::async(
            std::launch::async,
            [&]
            {
                entering.set_value();
                if (replace)
                {
                    fs_jobs(fs).begin_replacement(r.rig.replacements);
                }
                else
                {
                    r.array->begin_maintenance(stripe_maintenance_kind::rebalance);
                }
            }
        );
        entering.get_future().wait();
        const bool waited = job.wait_for(25ms) != std::future_status::ready;
        release.set_value();
        pending.get();
        job.get();
        check(waited && !r.hint(2 * unit), "job raced past an admitted reader");
        for (unsigned i = 0; !(replace ? fs_jobs(fs).step() : r.array->step_maintenance()); ++i)
        {
            check(i < 128, "job failed to finish");
        }
        check(replace ? r.array->redundancy_restored() : bands != r.array->zone_bands(), "job did not move data");
        const auto reads = r.array->read_stats().member_reads;
        delayed();
        check(reads == r.array->read_stats().member_reads, "hint crossed a band or membership change");
    }
    auto verify = [&](const shora_fs& current)
    {
        check(
            std::ranges::equal(
                current.read(ino, at, page),
                std::span(model).subspan(at, std::min(page, model.size() - at))
            ),
            "stale point read"
        );
        check(current.read(ino, 0, SIZE_MAX) == model, "live bytes after racing fill");
        if (version == 4)
        {
            check(
                current.open_point(point).read(ino, 0, SIZE_MAX) == original
                    && current.open_keep(keep).read(ino, 0, SIZE_MAX) == original,
                "history selected live bytes"
            );
        }
    };
    verify(fs);
    fs.cache_file(ino, select::drop);
    verify(fs);
    fs.sync();
    auto restart = r.rig.fork(power_cut_policy::drop_all);
    if (replace)
    {
        restart.restart({0});
    }
    auto array = restart.open(false);
    verify(shora_fs(*array, "files", mode::check));
}

void gc_race(unsigned version, std::size_t overwritten)
{
    std::promise<void> started;
    std::promise<void> release;
    auto go = release.get_future();
    std::atomic<bool> armed{};
    auto options = threaded();
    options.read_inflight_bytes = unit;
    options.test_hook = [&](const char* point, auto)
    {
        if (std::string_view(point) == "read.issued" && armed.exchange(false))
        {
            started.set_value();
            go.wait_for(10s);
        }
        return false;
    };
    auto model = numbered_pages();
    fixture r(options, raid_layout::raid10, 4096, version, model);
    auto& fs = *r.mount;
    const auto point = version == 4 ? fs.sample(1).id : 0;
    auto late = r.hint(2 * unit);
    auto busy = r.hint(unit);
    armed = true;
    auto in_flight = std::async(std::launch::async, r.hint());
    check(started.get_future().wait_for(5s) == std::future_status::ready, "hint failed to start");
    busy();
    check(r.array->read_stats().prefetch_dropped == 1, "over-budget hint issued");
    std::fill_n(model.begin(), overwritten, 211);
    fs.write(r.ino, 0, std::span(model).first(overwritten));
    fs.sync();
    // Batch reset drains active native operations. The hint finishes
    // without needing to reacquire the owner held by this collection.
    std::promise<void> collecting;
    auto gc = std::async(
        std::launch::async,
        [&]
        {
            collecting.set_value();
            return fs.collect();
        }
    );
    collecting.get_future().wait();
    const bool waited = gc.wait_for(25ms) != std::future_status::ready;
    release.set_value();
    in_flight.get();
    check(waited && gc.get(), "reset did not drain the hint");
    auto before = r.array->read_stats();
    late();
    check(r.array->read_stats().member_reads == before.member_reads, "hint read recycled zone");
    check(fs.stats().relocated >= model.size() - overwritten && fs.stats().resets, "GC missed the live suffix");
    check(fs.read(r.ino, 0, SIZE_MAX) == model, "stale bytes across reset");
    if (point)
    {
        auto old = fs.open_point(point);
        rejects([&] { old.read(r.ino, 0, page); });
        if (overwritten < model.size())
        {
            check(
                std::ranges::equal(old.read(r.ino, overwritten, page), std::span(model).subspan(overwritten, page)),
                "lost live historical suffix"
            );
        }
    }
    fs.sync();
    auto restart = r.rig.fork(power_cut_policy::drop_all);
    auto array = restart.open();
    shora_fs reader(*array, "files", mode::check);
    check(reader.read(r.ino, 0, 512_KiB) == model, "GC race changed recovered payload");
}

void full_proof_reuse()
{
    for (bool retain : {false, true})
    {
        auto options = threaded();
        options.retain_read_hints = retain;
        fixture r(options);
        auto& fs = *r.mount;
        const auto before = r.array->read_stats();
        for (auto offset : {0 * page, page})
        {
            if (auto fill = r.hint(offset))
            {
                fill();
            }
            check(fs.read(r.ino, offset, page) == byte_buffer(page, 13), "wrong checkpoint page");
        }
        const auto after = r.array->read_stats();
        check(
            after.member_reads - before.member_reads == (retain ? 1U : 2U) && after.cache_hits - before.cache_hits == 2
                && fs.tree_stats().payload_read == 2 * unit,
            "self-hit confused with a saved member read"
        );
        if (!retain)
        {
            continue;
        }
        // Slot zero now has a second access. One-off full-interval
        // hints compete for the other slot and must not displace it.
        for (std::uint64_t i = 1; i < 5; ++i)
        {
            r.hint(i * unit)();
            check(fs.read(r.ino, i * unit, page) == byte_buffer(page, 13), "cold page mismatch");
        }
        check(!r.hint(0) && r.hint(unit), "isolated hints displaced a reused checkpoint");
    }
}

void packed_pages()
{
    fixture r;
    auto& fs = *r.mount;
    auto ino = fs.create("packed").ino;
    for (std::size_t i = 0; i < 32; ++i)
    {
        fs.write(ino, i * 2 * page, byte_buffer(page, static_cast<std::uint8_t>(i + 1)));
    }
    fs.sync();
    auto first = fs.prepare_read_hint(ino, 0, page);
    auto last = fs.prepare_read_hint(ino, 30 * page, page);
    const auto before = r.array->read_stats().member_reads;
    first();
    last();
    check(
        fs.read(ino, 30 * page, page) == byte_buffer(page, 16) && fs.read(ino, 0, page) == byte_buffer(page, 1)
            && r.array->read_stats().member_reads == before + 1,
        "last page evicted a partial-demand shard before a delayed reader"
    );
}

enum class outcome
{
    warm,
    fail,
    cut,
    stopping
};

void join(outcome result, bool retain = false)
{
    std::promise<void> started;
    std::promise<void> joined;
    std::promise<void> release;
    auto go = release.get_future();
    std::atomic<bool> armed{};
    auto options = threaded();
    options.retain_read_hints = retain;
    options.test_hook = [&](const char* point, auto)
    {
        if (std::string_view(point) == "read.join")
        {
            joined.set_value();
        }
        if (std::string_view(point) == "read.issued" && armed.exchange(false))
        {
            started.set_value();
            go.wait_for(10s);
            if (result == outcome::fail)
            {
                throw error(errc::io, "leader failed");
            }
            if (result == outcome::cut)
            {
                throw power_cut_event();
            }
        }
        return false;
    };
    fixture r(options);
    auto& fs = *r.mount;
    constexpr auto at = 512_KiB;
    fs.write(r.ino, at, byte_buffer(2 * unit, 32));
    fs.sync();
    const auto before = r.array->read_stats();
    auto second = r.hint(at + page);
    armed = true;
    auto first = std::async(std::launch::async, r.hint(at));
    check(started.get_future().wait_for(5s) == std::future_status::ready, "missing leader");
    auto follower = std::async(std::launch::async, std::move(second));
    check(joined.get_future().wait_for(5s) == std::future_status::ready, "missing shard join");
    if (result == outcome::warm)
    {
        // Append a new stripe in the same band while the old one is pinned.
        fs.write(r.ino, at + 2 * unit, byte_buffer(2 * unit, 41));
        fs.sync();
    }
    if (result == outcome::stopping)
    {
        fs_jobs(fs).stop_waiters();
        check(!r.hint(at + unit), "stopping mount started new hint");
    }
    const bool waiting = follower.wait_for(5ms) != std::future_status::ready;
    release.set_value();
    bool cut = false;
    try
    {
        first.get();
    }
    catch (const power_cut_event&)
    {
        cut = true;
    }
    follower.get();
    check(waiting && cut == (result == outcome::cut), "follower lost leader lifetime");
    if (cut || result == outcome::stopping)
    {
        return;
    }
    auto after = r.array->read_stats();
    const bool ok = result == outcome::warm;
    check(
        after.member_reads - before.member_reads == ok && after.prefetched - before.prefetched == ok,
        "joined read duplicated I/O or cached a failure"
    );
    if (!ok)
    {
        r.hint(at)();
    }
    else
    {
        if (retain)
        {
            check(
                fs.read(r.ino, at, page) == byte_buffer(page, 32)
                    && fs.read(r.ino, at + page, page) == byte_buffer(page, 32)
                    && r.array->read_stats().member_reads == after.member_reads,
                "joined checkpoint readers reloaded the same verified shard"
            );
        }
        // The two-slot cache may evict the completed hint before the
        // follower's demand read. No user data travels with the signal.
        r.hint(0)();
        r.hint(unit)();
        check(static_cast<bool>(r.hint(at)), "pressure did not evict the hint");
        check(fs.read(r.ino, at + 2 * unit, page) == byte_buffer(page, 41), "same-band append lost");
    }
    check(fs.read(r.ino, at + page, page) == byte_buffer(page, 32), "follower read stale bytes");
}
} // namespace

void shorafs_read_hint_tests()
{
    eligibility();
    crossing();
    small_shards();
    overlays();
    faults();
    damaged_shard(true);
    damaged_shard(false);
    full_proof_reuse();
    invalid_proof(3, true);
    join(outcome::warm, true);
    job_changes();
    for (auto version : {3U, 4U})
    {
        moved_proofs(version);
        invalid_proof(version);
        gc_race(version, 512_KiB);
        gc_race(version, 384_KiB);
        for (auto action : {change::overwrite, change::truncate, change::relocate, change::replace})
        {
            race(version, action);
        }
    }
    packed_pages();
    for (auto result : {outcome::warm, outcome::fail, outcome::cut, outcome::stopping})
    {
        join(result);
    }
}
} // namespace tau::shora::test
