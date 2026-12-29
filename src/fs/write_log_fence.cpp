#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/fs/write_log_fence.hpp>
#include "../meta/write_log_format.hpp"
#include "../meta/write_log_hash.hpp"

#include <algorithm>

namespace tau::shora
{
namespace
{
namespace wl = write_log;
namespace codec = wl::format_v1;

// The same interrupted format must regenerate the same bytes, even if
// neither head survived. The store incarnation is random and the sequence
// cannot recur after detach. Include both rosters in their original order.
wl::binding configuration(
    const checkpoint_store& store,
    const std::string& volume,
    const byte_buffer& context,
    const wl::devices& logs,
    std::uint64_t base
)
{
    wl::binding config{};
    config.array = journal_incarnation(store.incarnation());
    config.volume = volume;
    config.legs = logs[1] ? 2 : 1;
    encoder e;
    e.string("shoraFS-empty-log-v1");
    e.string(store.incarnation());
    e.u64(base);
    e.u64(store.membership_epoch());
    e.u8(static_cast<std::uint8_t>(store.config().layout));
    e.u32(store.config().members);
    for (const auto& id : store.members())
    {
        e.string(id);
    }
    e.blob(store.payload());
    e.blob(context);
    e.string(volume);
    e.u32(config.legs);
    auto size = logs[0]->size();
    for (std::size_t i = 0; i < config.legs; ++i)
    {
        const auto& dev = *logs[i];
        config.roster[i].identity = dev.identity();
        e.string(dev.identity());
        e.u64(dev.size());
        size = std::min(size, dev.size());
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
    if (logs[1])
    {
        config.roster[1].id = id(5);
    }
    require(size >= 6 * wl::block_bytes, errc::bounds, "write log needs two heads and two segments");
    const auto blocks = size / wl::block_bytes - 2;
    const auto segment = std::min<std::uint64_t>(blocks / 2, wl::max_segment_bytes / wl::block_bytes);
    config.segment_bytes = static_cast<std::uint32_t>(segment * wl::block_bytes);
    config.segments = blocks / segment;
    return config;
}

byte_buffer manifest(std::uint64_t base, const wl::binding& config)
{
    encoder e;
    e.u64(base);
    e.string(config.volume);
    e.blob(config.geometry);
    e.blob(codec::genesis(config).chain);
    for (std::size_t i = 0; i < config.legs; ++i)
    {
        e.string(config.roster[i].identity);
    }
    return std::move(e.bytes);
}

wl::head empty_head(const wl::binding& config)
{
    const auto zero = codec::genesis(config);
    return {1, {}, zero, zero};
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
                require(
                    !codec::decode_head(config, bytes, leg, copy)
                        && std::ranges::equal(bytes, expected, [](auto a, auto b) { return !a || a == b; }),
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
    mode layout
)
{
    require(
        (layout == mode::mirror && logs[1]) || (layout == mode::single && !logs[1]),
        errc::invalid,
        "expected both write log legs or explicit single-device mode"
    );
    return transition(members, volume, logs, true);
}

void write_log_fence::detach(const zoned_file_set& members, const std::string& volume, const wl::devices& logs)
{
    transition(members, volume, logs, false);
}

write_log::binding write_log_fence::transition(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    bool binding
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
    stripe_array array({report, true, true}, std::move(selected), members.data);
    auto& store = array.store_;
    require(
        array.format_version() == 9 && !store.maintenance(),
        errc::unsupported,
        "write log requires an idle native v9 array"
    );
    std::array<std::shared_ptr<void>, 2> leases{};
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
                && !std::ranges::any_of(members.data, aliases) && (!i || !aliases(logs[0])),
            errc::invalid,
            "invalid or aliased write log device"
        );
        leases[i] = logs[i]->try_acquire_writer();
        require(leases[i] != nullptr, errc::resource, "write log device unavailable");
    }

    array.audit_replicas(report, false);
    array.audit_stripes(report);
    report.complete = true;
    // Only the final certificate fan-out may be incomplete. Verify it
    // separately below, after matching the log and previous generation.
    report.checkpoint_errors = 0;
    require(report.clean(), errc::corrupt, "write log requires clean native media and journal");
    const shora_fs fs(array, volume, shora_fs::mode::check);
    const auto index = "fs/" + volume;
    require(
        fs.format_version() == 3 && array.indexes_.at(index).owner == volume,
        errc::unsupported,
        "write log requires shoraFS Format 3"
    );
    const auto context = array.index_context(index);
    auto at = [&](std::uint64_t base) { return configuration(store, volume, context, logs, base); };
    const auto fence = store.log_fence();
    auto base = store.sequence();
    if (!fence.empty())
    {
        decoder d{fence};
        base = d.u64();
        require(
            base && base < store.sequence() && store.sequence() - base <= 2,
            errc::corrupt,
            "invalid write log checkpoint sequence"
        );
    }
    else if (!binding)
    {
        // The last detach certificate can reach disk before its reply.
        // No tombstone is needed: both untouched heads name the old cut.
        require(base > 3, errc::invalid, "no write log binding");
        base -= 3;
        if (!check_heads(at(base), logs, false))
        {
            --base;
        }
    }
    const auto config = at(base);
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
    return config;
}
} // namespace tau::shora
