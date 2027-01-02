#include <tau/shora/fs/write_log_fence.hpp>
#include "../meta/write_log_format.hpp"
#include "../meta/write_log_hash.hpp"
#include "logged_state.hpp"

#include <algorithm>
#include <thread>

namespace tau::shora
{
namespace
{
namespace wl = write_log;
namespace codec = wl::format_v3;

void stage(const write_log_fence::progress& done, std::string_view name)
{
    if (done)
    {
        done(name);
    }
}

// The same interrupted format must regenerate the same bytes, even if
// neither head survived. The store incarnation is random and the sequence
// cannot recur after detach. Include both rosters in their original order.
wl::binding configuration(
    const checkpoint_store& store,
    const std::string& volume,
    const stripe_array& array,
    const wl::devices& logs,
    std::uint64_t base,
    const std::string& lost_identity = {},
    std::uint64_t lost_bytes = 0
)
{
    wl::binding config{};
    config.array = journal_incarnation(store.incarnation());
    config.volume = volume;
    config.legs = logs[1] || lost_bytes ? 2 : 1;
    encoder e;
    e.string("shoraFS-inline-log-v3");
    e.string(store.incarnation());
    e.u64(base);
    e.u64(store.membership_epoch());
    e.u8(static_cast<std::uint8_t>(store.config().layout));
    e.u32(store.config().members);
    for (const auto& id : store.members())
    {
        e.string(id);
    }
    // Neither the checkpoint nor the index context survives a drain.
    e.u32(array.block_size());
    e.u64(array.stripe_bytes());
    const auto zones = array.report_volume(volume);
    e.u64(zones.size());
    e.u64(zones.front().length);
    e.u64(zones.front().capacity);
    e.u64(array.index_limit("fs/" + volume));
    e.string(volume);
    e.u32(config.legs);
    auto size = UINT64_MAX;
    for (std::size_t i = 0; i < config.legs; ++i)
    {
        const auto bytes = logs[i] ? logs[i]->size() : lost_bytes;
        config.roster[i].identity = logs[i] ? logs[i]->identity() : lost_identity;
        e.string(config.roster[i].identity);
        e.u64(bytes);
        size = std::min(size, bytes);
    }
    config.geometry = codec::sha256({e.bytes});
    auto id = [&](std::uint8_t tag)
    {
        wl::uuid result{};
        const std::array domain{tag};
        std::ranges::copy_n(codec::sha256({config.geometry, domain}).begin(), result.size(), result.begin());
        return result;
    };
    config.filesystem = id(1);
    config.log_set = id(2);
    config.epoch = id(3);
    config.roster[0].id = id(4);
    if (config.legs == 2)
    {
        config.roster[1].id = id(5);
    }
    require(size >= 6 * wl::block_bytes, errc::bounds, "write log needs two heads and two segments");
    const auto blocks = size / wl::block_bytes - 2;
    // A partial floor holds a whole segment. Prefer four slots, but
    // leave room for a header and two maximum unaligned inline writes
    // (17 images plus one framing block each) before splitting further.
    constexpr auto pair = 1 + 2 * (logged_session::inline_limit / wl::block_bytes + 2);
    const auto slots = blocks >= 4 * pair ? 4 : 2;
    const auto segment = std::min<std::uint64_t>(blocks / slots, wl::max_segment_bytes / wl::block_bytes);
    config.segment_bytes = static_cast<std::uint32_t>(segment * wl::block_bytes);
    config.segments = blocks / segment;
    return config;
}

byte_buffer manifest(std::uint64_t base, const wl::binding& config)
{
    encoder e;
    e.u64(base);
    e.u32(3); // Binding version. A certified range can now span 64 MiB.
    e.u32(config.alignment);
    e.string(config.volume);
    e.blob(config.geometry);
    e.blob(codec::genesis(config).chain);
    for (std::size_t i = 0; i < config.legs; ++i)
    {
        e.string(config.roster[i].identity);
    }
    return std::move(e.bytes);
}

// The alignment belongs to the set, even when its stricter leg is absent.
// Version 2 put the alignment directly after the base sequence.
std::uint32_t bound_alignment(decoder& d)
{
    require(d.u32() == 3, errc::unsupported, "unsupported write log binding (expected version 3)");
    const auto alignment = d.u32();
    require(
        alignment == wl::sector_bytes || alignment == wl::block_bytes,
        errc::unsupported,
        "bad write log alignment"
    );
    return alignment;
}

// A detach retry may have no fence left. Read the original layout
// from A before checking both complete heads and the detach receipt.
std::uint32_t detached_alignment(const wl::devices& logs)
{
    const auto block = codec::read_exact(*logs[0], 0, wl::block_bytes);
    return require_value(codec::head_alignment(block), errc::corrupt, "missing detached log head");
}

wl::head empty_head(const wl::binding& config)
{
    const auto zero = codec::genesis(config);
    return {1, {}, zero, zero};
}

void check_devices(const zoned_file_set& members, const checkpoint_store& store, const wl::devices& logs)
{
    for (std::size_t i = 0; i < logs.size(); ++i)
    {
        if (!logs[i])
        {
            continue;
        }
        const auto* domain = logs[i]->flush_domain();
        auto aliases = [&](const auto& member) { return domain && domain == member->flush_domain(); };
        require(
            !logs[i]->identity().empty() && logs[i]->identity().size() <= 128
                && !store.knows_device(logs[i]->identity()) && !std::ranges::any_of(members.metadata, aliases)
                && !std::ranges::any_of(members.data, aliases) && (!i || !logs[0] || !aliases(logs[0])),
            errc::invalid,
            "invalid or aliased write log device"
        );
    }
}

auto acquire_logs(const wl::devices& logs)
{
    std::array<std::shared_ptr<void>, 2> leases{};
    for (std::size_t i = 0; i < logs.size(); ++i)
    {
        if (logs[i])
        {
            leases[i] = logs[i]->try_acquire_writer();
            require(leases[i] != nullptr, errc::resource, "write log device unavailable");
        }
    }
    return leases;
}

// Only a zero-to-genesis tear is a candidate for finishing format.
// Validate every copy before changing any. Never repair a bound log.
bool check_heads(const wl::binding& config, const wl::devices& logs, bool preparing)
{
    const auto empty = empty_head(config);
    bool complete = true;
    for (std::uint32_t copy = 0; copy < 2; ++copy)
    {
        for (std::uint32_t leg = 0; leg < config.legs; ++leg)
        {
            const auto bytes = codec::read_exact(*logs[leg], copy * wl::block_bytes, wl::block_bytes);
            const auto expected = codec::encode_head(config, empty, leg, copy);
            if (!complete)
            {
                require(
                    std::ranges::all_of(bytes, [](auto b) { return !b; }),
                    errc::invalid,
                    "out-of-order write log format"
                );
            }
            else if (bytes != expected)
            {
                if (!preparing)
                {
                    return false;
                }
                // A torn bank can already contain one complete genesis
                // record. Reject any other valid binding or generation.
                const unsigned records = config.alignment == wl::sector_bytes ? 2 : 1;
                for (unsigned i = 0; i < records; ++i)
                {
                    const auto record = codec::decode_head(config, bytes, leg, copy, i);
                    require(!record || *record == empty, errc::invalid, "nonempty write log");
                }
                require(
                    std::ranges::equal(bytes, expected, [](auto a, auto b) { return !a || a == b; }),
                    errc::invalid,
                    "write log device is not blank or has a different binding"
                );
                complete = false;
            }
        }
    }
    return complete;
}

void initialize(const wl::binding& config, const wl::devices& logs)
{
    const auto empty = empty_head(config);
    for (std::uint32_t copy = 0; copy < 2; ++copy)
    {
        for (std::uint32_t leg = 0; leg < config.legs; ++leg)
        {
            const auto bytes = codec::encode_head(config, empty, leg, copy);
            const auto offset = copy * wl::block_bytes;
            if (codec::read_exact(*logs[leg], offset, wl::block_bytes) != bytes)
            {
                logs[leg]->write_fua(offset, bytes);
            }
        }
    }
    require(check_heads(config, logs, false), errc::io, "write log format failed verification");
}
} // namespace

write_log::binding write_log_fence::bind(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    mode layout,
    std::optional<std::uint32_t> log_block,
    arena_plan* plan
)
{
    require(
        (layout == mode::mirror && logs[1]) || (layout == mode::single && !logs[1]),
        errc::invalid,
        "expected both write log legs or explicit single-device mode"
    );
    return transition(members, volume, logs, true, log_block, plan);
}

void write_log_fence::detach(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    const progress& done
)
{
    transition(members, volume, logs, false, {}, nullptr, done);
    stage(done, "finish");
}

// Keep the audit assembly private. In particular, a writable *log*
// must never cause the normal native recovery checkpoint at this cut.
std::unique_ptr<stripe_array> write_log_fence::open(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    access purpose,
    std::optional<std::uint64_t> lost_leg_bytes,
    wl::binding& config,
    logged_index_cache cache
)
{
    require(!per_request_durability, errc::unsupported, "write log requires the write-back build");
    const bool writable = purpose != access::inspect;
    require(
        lost_leg_bytes ? !writable && *lost_leg_bytes && (logs[0] == nullptr) != (logs[1] == nullptr)
                       : logs[0] != nullptr,
        errc::invalid,
        "expected the log roster or a known mirror survivor"
    );
    auto selected = checkpoint_store::select(members.metadata, writable, true);
    require(!selected.log_fence().empty(), errc::invalid, "no write log binding");
    native_media_audit report{};
    auto array = std::unique_ptr<stripe_array>(new stripe_array(
        {report, writable, true, cache.checksums, "fs/" + volume, cache.files},
        std::move(selected),
        members.data
    ));
    auto& store = array->store_;
    require(
        array->format_version() == 9 && !store.maintenance() && !report.uncorrectable
            && array->has_index("fs/" + volume) && array->indexes_.at("fs/" + volume).owner == volume,
        errc::corrupt,
        "write log needs an intact native v9 base"
    );
    check_devices(members, store, logs);
    const auto fence = store.log_fence();
    decoder d{fence};
    const auto base = d.u64();
    require(base && base < store.sequence() && store.sequence() - base >= 2, errc::invalid, "incomplete binding");
    const auto alignment = bound_alignment(d);
    std::string lost;
    if (lost_leg_bytes)
    {
        // The original sizes are part of the geometry digest. Never
        // substitute the surviving device's size for the missing one.
        (void)d.string();
        (void)d.blob();
        (void)d.blob();
        const auto first = d.string();
        lost = logs[0] ? d.string() : first;
    }
    config = configuration(store, volume, *array, logs, base, lost, lost_leg_bytes.value_or(0));
    config.alignment = alignment;
    require(fence == manifest(base, config), errc::invalid, "wrong volume, array or write log roster");
    if (writable)
    {
        require(
            (!report.journal_errors || purpose == access::repair) && members.metadata.size() == store.members().size()
                && members.data.size() == store.members().size(),
            errc::resource,
            "write log needs a healthy native roster"
        );
        // Recovery already checks the reachable graph and journal.
        // Do not read unrelated payload or scrub redundant copies here.
        for (const auto& [id, item] : array->indexes_)
        {
            require(item.tree->membership_ready(), errc::resource, "incomplete native index membership");
        }
        if (store.sequence() == base + 2 && purpose != access::repair)
        {
            require(store.healthy(), errc::resource, "finish write log binding");
        }
        array->checkpoint_only_ = true;
        array->find_remaps();
    }
    return array;
}

// Only after validating the base, both anchors and the entire suffix.
// Persist even readable certificates following a failed final barrier.
void write_log_fence::resume(stripe_array& array)
{
    auto& store = array.store_;
    const auto fence = store.log_fence();
    // Even at genesis the inactive bank can hold a torn repair or
    // a different predecessor. Open requires a complete second bind
    // checkpoint. A later partial publication still needs its predecessor.
    for (const auto& device : store.devices_)
    {
        device->flush();
    }
    if (!store.healthy())
    {
        store.verify_bound_predecessor(fence);
        // A self-contained certificate has no separate preparation on
        // the lagging member. Require every replica of the selected
        // graph before completing an interrupted fan-out.
        native_media_audit report{};
        array.audit_replicas(report, false);
        require(!report.replica_errors, errc::corrupt, "incomplete bound checkpoint replicas");
    }
    store.verify_bank(store.sequence(), fence, true);
    require(array.writable(), errc::resource, "write log needs healthy native members");
}

void write_log_fence::verify_checkpoint(stripe_array& array)
{
    auto& store = array.store_;
    store.verify_bank(store.sequence(), store.log_fence());
}

void write_log_fence::verify(stripe_array& array, const progress& done)
{
    verify_checkpoint(array);
    native_media_audit report{};
    journal_reader reader(
        array.store_,
        array.journal_descriptor(),
        array.journal_.region_offset,
        array.options_.journal_cache_bytes
    );
    array.audit_journal(report, reader.recover());
    stage(done, "journal");
    array.audit_replicas(report, false, true);
    stage(done, "replicas");
    array.audit_stripes(report);
    stage(done, "stripes");
    report.complete = true;
    require(report.clean(), errc::corrupt, "write log checkpoint failed verification");
}

scrub_report write_log_fence::repair(const zoned_file_set& members, const std::string& volume, const wl::devices& logs)
{
    wl::binding config;
    auto array = open(members, volume, logs, access::repair, {}, config);
    auto& store = array->store_;
    const auto leases = acquire_logs(logs);
    const auto fence = store.log_fence();
    const auto index = "fs/" + volume;
    const auto context = array->index_context(index);

    // A writer could repair heads or release a prefix during open. Replay
    // read-only under our leases, checking even base data hidden by the log.
    const auto replay = [&](bool final)
    {
        const logged_session view(members, volume, logs, logged_session::mode::read_only);
        const auto& s = *view.state_;
        require(s.inspected.complete, errc::corrupt, "incomplete write log heads");
        auto& cold = *s.array;
        require(
            cold.store_.log_fence() == fence && cold.store_.sequence() == store.sequence()
                && cold.index_context(index) == context,
            errc::corrupt,
            "bound repair changed the filesystem checkpoint"
        );
        if (final)
        {
            verify(cold);
        }
        view.check();
        // A cut between an install and its release still needs the
        // ordinary pack check, including bytes past EOF. Leave F behind.
        if (s.inspected.selected.floor.lsn != s.space.applied)
        {
            s.verify_pack(final);
        }
        return s.inspected.selected;
    };
    auto report = array->scrub_media();
    if (!report.complete || report.unrepairable)
    {
        return report;
    }
    const bool clean = !report.errors && !array->pending_remaps();
    const auto head = replay(clean);
    if (clean)
    {
        return report;
    }
    const auto shards = report.counts[static_cast<std::size_t>(damage_kind::data_shard)]
                        + report.counts[static_cast<std::size_t>(damage_kind::parity)];
    if (shards || array->pending_remaps())
    {
        for (const auto& member : array->read_stats().repairs)
        {
            require(!member.failing, errc::resource, "band repair suspended for a failing member");
        }
    }

    // An interrupted scrub can still reference other damaged copies.
    // Require a complete bound predecessor and a verified source for
    // every object before completing the selected bank. Never release F.
    if (!store.healthy())
    {
        store.verify_bound_predecessor(fence);
    }
    for (const auto& device : members.metadata)
    {
        device->flush();
    }
    if (!store.healthy())
    {
        store.repair_bound_preparations();
    }
    store.verify_bank(store.sequence(), fence, true);
    require(array->writable(), errc::resource, "write log needs healthy native members");

    array->begin_maintenance(stripe_maintenance_kind::scrub, array->options_.read_repair_kib_per_second);
    while (array->maintenance_status())
    {
        std::this_thread::sleep_for(array->maintenance_delay());
        array->step_maintenance();
    }
    auto result = array->maintenance_report();
    if (!result.resolved())
    {
        return result;
    }
    // A pointer ahead of the sealed prefix needs remap even if every
    // committed shard verified. A scrub relocation already clears its mark.
    const auto remaps = array->pending_remaps();
    while (array->pending_remaps())
    {
        array->step_remap();
    }

    // Reassemble with fresh caches before crediting the original findings.
    // A single checkpoint can retire several pages and journal copies.
    require(replay(true) == head, errc::corrupt, "write log changed during repair");
    report.repaired_metadata = report.errors - report.interrupted - shards;
    report.repaired_shards = shards;
    report.repaired_zones = result.repaired_zones + remaps;
    return report;
}

write_log::binding write_log_fence::detach_drained(shora_fs& fs, const wl::devices& logs, const progress& done)
{
    auto& array = fs.array_;
    auto& store = array.store_;
    const auto fence = store.log_fence();
    const auto receipt = store.detach_receipt();
    // The first ordinary certificate removes both the dependency
    // and the context extension. Keep a receipt until the next
    // ordinary edit so retries can identify both final banks.
    const bool converting = !fence.empty();
    require(converting || !fs.log_points_, errc::invalid, "invalid detach state");
    decoder d{converting ? fence : receipt};
    const auto origin = d.u64();
    const auto target = converting ? checked_add(store.sequence(), 2) : d.u64();
    require(
        origin && origin < store.sequence() && store.sequence() <= target
            && (converting || target - store.sequence() <= 1),
        errc::corrupt,
        "bad detach sequence"
    );
    auto config = configuration(store, fs.volume_, array, logs, origin);
    config.alignment = converting ? bound_alignment(d) : detached_alignment(logs);
    const auto required = manifest(origin, config);
    require(!converting || fence == required, errc::invalid, "wrong write log binding");
    const auto checked = wl::inspect(config, logs, fs.log_points_);
    const auto& head = checked.selected;
    require(
        head.floor == head.committed
            && (!converting
                || (fs.log_points_
                        ? fs.log_points_->applied == head.committed && fs.log_points_->required == head.committed
                        : head == empty_head(config))),
        errc::invalid,
        "write log needs drain"
    );
    require(checked.complete, errc::corrupt, "incomplete write log heads");
    encoder record;
    record.u64(origin);
    record.u64(target);
    record.blob(codec::common_digest(config, head));
    require(converting || receipt == record.bytes, errc::invalid, "different detached write log");
    for (const auto& device : store.devices_)
    {
        device->flush();
    }
    if (!store.healthy())
    {
        if (store.sequence() == target)
        {
            store.verify_bank(target - 1, {});
        }
        else
        {
            store.verify_bound_predecessor(required);
        }
    }
    store.verify_bank(store.sequence(), fence, true);
    stage(done, "anchors");
    if (converting && fs.delta_slots_)
    {
        // Keep the fence and anchors through this publication. Compute
        // the receipt against the newly certified flat predecessor.
        array.checkpoint_only_ = true;
        fs.fold_deltas();
        stage(done, "fold");
        verify(array, done);
        return detach_drained(fs, logs, done);
    }
    store.detaching_ = std::move(record.bytes);
    if (converting)
    {
        array.checkpoint_only_ = true;
        fs.writable_ = true;
        fs.log_points_.reset();
        shora_fs::edit(fs).publish();
        array.flush();
        stage(done, "publish");
        verify(array, done);
    }
    if (store.sequence() < target)
    {
        const auto payload = store.payload();
        store.commit_image(payload, nullptr);
    }
    store.verify_bank(target - 1, {});
    store.verify_bank(target, {});
    stage(done, "banks");
    const shora_fs ordinary(array, fs.volume_, shora_fs::mode::check, 0, 3, fs.lease_, nullptr);
    stage(done, "ordinary");
    return config;
}

write_log::binding write_log_fence::transition(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    bool binding,
    std::optional<std::uint32_t> log_block,
    arena_plan* plan,
    const progress& done
)
{
    require(!per_request_durability, errc::unsupported, "write log requires the write-back build");
    require(
        logs[0] && (!logs[1] || logs[0]->identity() != logs[1]->identity()),
        errc::invalid,
        "missing or duplicate write log device"
    );
    auto selected = checkpoint_store::select(members.metadata, true, true);
    require(
        !selected.maintenance() && members.metadata.size() == selected.members().size()
            && members.data.size() == selected.members().size(),
        errc::resource,
        "write log needs the exact healthy native roster"
    );
    native_media_audit report{};
    // Keep decoded leaves from the physical allocator walk for the
    // canonical comparison and subsequent filesystem check.
    stripe_array array({report, true, true, 8192, "fs/" + volume, 65536}, std::move(selected), members.data);
    auto& store = array.store_;
    require(
        array.format_version() == 9 && !store.maintenance(),
        errc::unsupported,
        "write log requires an idle native v9 array"
    );
    check_devices(members, store, logs);
    const auto leases = acquire_logs(logs);

    stage(done, "assemble");
    array.audit_replicas(report, false, true);
    stage(done, "replicas");
    array.audit_stripes(report);
    stage(done, "stripes");
    report.complete = true;
    // Only the final certificate fan-out may be incomplete. Verify it
    // separately below, after matching the log and previous generation.
    report.checkpoint_errors = 0;
    require(report.clean(), errc::corrupt, "write log requires clean native media and journal");
    shora_fs fs(array, volume, shora_fs::mode::check, 0, 3, {}, nullptr, shora_fs::log_access::audit);
    stage(done, "filesystem");
    const auto index = "fs/" + volume;
    require(
        fs.format_version() == 3 && array.indexes_.at(index).owner == volume,
        errc::unsupported,
        "write log requires shoraFS Format 3"
    );
    const auto fence = store.log_fence();
    // A native repair can advance the checkpoint before the first
    // filesystem edit. Use the receipt protocol for that cut too.
    if (!binding
        && (fs.log_points_ || !store.detach_receipt().empty()
            || (!fence.empty() && array.journal_layout().epoch == store.sequence())))
    {
        return detach_drained(fs, logs, done);
    }
    auto base = store.sequence();
    std::uint32_t alignment = 0;
    if (!fence.empty())
    {
        decoder d{fence};
        base = d.u64();
        alignment = bound_alignment(d);
        require(!log_block || *log_block == alignment, errc::invalid, "different bound log block size");
        require(
            base && base < store.sequence() && store.sequence() - base <= 2,
            errc::corrupt,
            "invalid write log checkpoint sequence"
        );
    }
    else if (binding)
    {
        alignment = wl::frame_alignment(logs, log_block);
    }
    else
    {
        alignment = detached_alignment(logs);
        // The last detach certificate can reach disk before its reply.
        // No tombstone is needed: both untouched heads name the old cut.
        require(base > 3, errc::invalid, "no write log binding");
        base -= 3;
        auto prior = configuration(store, volume, array, logs, base);
        prior.alignment = alignment;
        if (!check_heads(prior, logs, false))
        {
            --base;
        }
    }
    auto config = configuration(store, volume, array, logs, base);
    config.alignment = wl::frame_alignment(logs, alignment);
    const auto required = manifest(base, config);
    const auto step = store.sequence() - base;
    const byte_buffer ordinary;
    const auto& current = step == 1 || step == 2 ? required : ordinary;
    require(fence == current, errc::invalid, "wrong volume, array or write log roster");
    require(binding || step >= 2, errc::resource, "finish write log binding before detach");
    const auto detached = checked_add(base, 4);
    const auto target = binding ? base + 2 : detached;
    require(step || store.healthy(), errc::resource, "write log bind needs healthy checkpoint replicas");
    const bool complete = check_heads(config, logs, !step);
    require(!step || complete, errc::corrupt, "write log is not empty, intact and current");
    if (!complete)
    {
        store.audit_history();
    }
    // A failed FUA can still be readable after process death.
    for (const auto& log : logs)
    {
        if (log)
        {
            log->flush();
        }
    }
    if (!complete)
    {
        initialize(config, logs);
    }
    const auto zero = codec::genesis(config);
    const auto inspected = wl::inspect(config, logs, wl::recovery_points{zero, zero});
    require(inspected.selected == empty_head(config), errc::corrupt, "write log must be empty");

    // Reopening after process death can also find a certificate whose
    // flush failed. Persist it before reusing the predecessor bank.
    for (const auto& device : members.metadata)
    {
        device->flush();
    }
    if (!store.healthy())
    {
        store.verify_bank(store.sequence() - 1, step == 2 || step == 3 ? required : ordinary);
        store.verify_bank(store.sequence(), current, true);
    }
    // Keep the verified native image and journal epoch, as in a store
    // repair. No native writer runs and no map slot can be recycled.
    const auto payload = store.payload();
    const auto& next = binding ? required : ordinary;
    while (store.sequence() < target)
    {
        store.commit_image(payload, &next);
        store.verify_bank(store.sequence(), next);
    }
    store.verify_bank(target - 1, next);
    store.verify_bank(target, next);
    if (plan)
    {
        // Pressure is a fraction of free slots at the last installed
        // base. Fund the entire ring so slots reach 51% no earlier.
        const auto per = shora_fs::slots_per_page;
        const auto live = fs.high_ - fs.free_.size();
        const auto frames = std::min(ring_frames(config), frame_limit(config));
        *plan = {fs.limit_ / per, live, frames, (live + frames * rewrite_slots + per - 1) / per};
    }
    return config;
}
} // namespace tau::shora
