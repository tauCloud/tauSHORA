// The native array's use of the metadata journal (RFC 0023 4.4-4.7, S1-7c, S1-7d): one transaction of
// zone deltas per committed request, replay at assembly, and the recovery checkpoint that starts a new
// epoch on every writable assembly (J4) and after every maintenance publication (J5c). Tails reach
// their slots only at checkpoints; in between, the journal carries them as append patches or
// replacements.
#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <exception>
#include <map>
#include <memory>

namespace tau::shora
{
namespace jf = journal_format;
namespace jr = journal_replay;

jf::journal_descriptor stripe_array::journal_descriptor() const
{
    return {
        .incarnation = journal_incarnation(store_.incarnation()),
        .epoch = journal_.epoch,
        .next_lsn = journal_.next_lsn,
        .membership = journal_.membership,
        .region_bytes = journal_.region_bytes,
        .group_max_bytes = journal_.group_max_bytes,
        .replicas = journal_replicas(store_.config()),
    };
}

jr::replay_limits stripe_array::replay_limits() const
{
    const auto stripes = checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_;
    require(stripes <= UINT32_MAX, errc::bounds, "native zone has too many stripes");
    return {
        .zones = zone_count_,
        .width = store_.config().members,
        .bands = physical_zones_,
        .stripes = static_cast<std::uint32_t>(stripes),
        .stripe_bytes = static_cast<std::uint32_t>(stripe_bytes()),
        .block_size = geometry_.block_size,
    };
}

bool stripe_array::journal_loss() const
{
    std::scoped_lock lock(mutex_);
    return journal_loss_;
}

void stripe_array::checkpoint()
{
    std::scoped_lock lock(mutex_);
    publish();
}

void stripe_array::commit_zones()
{
    require(can_write(), errc::read_only, "native array is read-only");
    const auto& checksums = *index(checksum_index).tree;
    // A commit that releases a band (reset, remap) checkpoints by policy: the band is reclaimed only
    // once no durable checkpoint references it (B1), which keeps spare bands turning over.
    const bool releases = std::ranges::any_of(
        dirty_zones_,
        [&](auto i)
        { return zones_[i].committed_band != no_band && zones_[i].committed_band != zones_[i].current.band; }
    );
    if (!journal_writer_ || releases || journal_writer_->checkpoint_due() || checksums.checkpoint_due())
    {
        publish();
        return;
    }
    journal_transaction txn(journal_.group_max_bytes, journal_.region_bytes);
    std::vector<std::uint32_t> sums;
    for (auto index : dirty_zones_)
    {
        const auto& r = zones_[index];
        const auto& z = r.current;
        auto state = z.state;
        if (state == zone_state::implicit_open || state == zone_state::explicit_open)
        {
            // Open and close are volatile (2.2): an open zone comes back closed, or empty.
            state = valid_bytes(z) ? zone_state::closed : zone_state::empty;
        }
        // A tail that only grew since the last commit is an append patch at the committed length;
        // sealed stripes or a new generation replace it (4.3).
        const bool replaced = z.generation != r.committed_generation || z.sealed != r.committed_sealed;
        const std::uint32_t offset = replaced ? 0 : r.committed_tail;
        require(offset <= z.tail.size(), errc::corrupt, "native tail shrank without sealing a stripe");
        jf::zone_delta delta{
            .fields =
                {
                    .zone = index,
                    .generation_before = r.committed_generation,
                    .generation_after = z.generation,
                    .state_after = static_cast<std::uint8_t>(state),
                    .band_after = z.band,
                    .sealed_before = r.committed_sealed,
                    .sealed_after = static_cast<std::uint32_t>(z.sealed),
                    .width = store_.config().members,
                    .tail_offset = offset,
                    .tail_length_after = static_cast<std::uint32_t>(z.tail.size()),
                    .tail_crc_after = crc32c(z.tail),
                },
            .sums = {},
            .tail_patch = std::span(z.tail).subspan(offset),
        };
        sums.clear();
        for (std::size_t stripe = delta.fields.sealed_base(); stripe < z.sealed; ++stripe)
        {
            const auto shard = stripe_checksums(z, stripe);
            sums.insert(sums.end(), shard.begin(), shard.end());
        }
        delta.sums = sums;
        txn.add(delta);
    }
    if (!journal_writer_->fits(txn))
    {
        publish();
        return;
    }
    // Every stripe a delta references was made durable before the request completed, and tails live
    // in the transaction itself, so the barrier has nothing left to flush (J1).
    try
    {
        journal_writer_->commit(store_, txn, {});
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    bands_.durable();
    for (auto index : dirty_zones_)
    {
        zones_[index].commit();
    }
    dirty_zones_.clear();
    durable_seq_ = completed_seq_;
    if (!txn.empty())
    {
        ++journal_commits_;
    }
}

// The sink replay applies through (4.6 step 4). Callbacks run inside the noexcept core, so a C++
// failure is kept and rethrown once apply returns.
struct stripe_array::replay_sink_impl
{
    // Step 5: a zone whose tail the journal only appended to keeps its patches here until the
    // referenced record is read; a replaced tail or a new generation never reads it (4.6).
    struct lazy_tail
    {
        bool referenced = false; // the base is the checkpoint's record, not yet read
        bool changed = false;    // the tail or generation changed since the checkpoint
        byte_buffer patches;     // appended bytes, in order
        std::vector<std::pair<std::uint32_t, std::uint32_t>> checks; // length and CRC after each patch
    };

    stripe_array* array = nullptr;
    std::vector<lazy_tail> tails;
    std::exception_ptr failure;

    template <class F>
    status guard(const F& body) noexcept
    {
        try
        {
            body();
            return {};
        }
        catch (...)
        {
            failure = std::current_exception();
            return fail(errc::invalid, "native journal replay failed");
        }
    }

    static replay_sink_impl& self(void* context)
    {
        return *static_cast<replay_sink_impl*>(context);
    }

    std::uint32_t tail_length(std::uint32_t zone) const
    {
        const auto& lazy = tails[zone];
        return lazy.referenced ? array->zones_[zone].referenced.length + static_cast<std::uint32_t>(lazy.patches.size())
                               : static_cast<std::uint32_t>(array->zones_[zone].current.tail.size());
    }

    static status state(void* context, std::uint32_t zone, jr::zone_state& out)
    {
        auto& sink = self(context);
        const auto& z = sink.array->zones_[zone].current;
        out = {
            .generation = z.generation,
            .sealed = static_cast<std::uint32_t>(z.sealed),
            .band = z.band,
            .tail_length = sink.tail_length(zone),
        };
        return {};
    }

    static std::uint32_t band_owner(void* context, std::uint32_t band)
    {
        return self(context).array->bands_.live_owner(band);
    }

    static status zone(void* context, const jf::zone_delta_view& delta)
    {
        auto& sink = self(context);
        return sink.guard(
            [&]
            {
                auto& a = *sink.array;
                const auto& f = delta.fields;
                auto& z = a.zones_[f.zone].current;
                auto& lazy = sink.tails[f.zone];
                const auto before = sink.tail_length(f.zone);
                const bool reset = f.generation_after != f.generation_before;
                if (reset)
                {
                    // A new generation: the zone was reset before the rest applies (4.3).
                    z.generation = f.generation_after;
                    z.sealed = 0;
                    z.tail.clear();
                }
                if (f.band_after != z.band)
                {
                    if (z.band != no_band)
                    {
                        value_or_throw(a.bands_.transfer(z.band, f.zone, band_allocator::no_owner));
                    }
                    if (f.band_after != no_band)
                    {
                        value_or_throw(a.bands_.transfer(f.band_after, band_allocator::no_owner, f.zone));
                    }
                    z.band = f.band_after;
                }
                z.sealed = f.sealed_after;
                if (reset || f.tail_offset == 0)
                {
                    lazy.referenced = false;
                    lazy.patches.clear();
                    lazy.checks.clear();
                }
                if (lazy.referenced)
                {
                    // An append to the referenced record: its CRC is checked once the record is read.
                    lazy.patches.insert(lazy.patches.end(), delta.tail_patch.begin(), delta.tail_patch.end());
                    lazy.checks.emplace_back(f.tail_length_after, f.tail_crc_after);
                }
                else
                {
                    z.tail.resize(f.tail_offset);
                    z.tail.insert(z.tail.end(), delta.tail_patch.begin(), delta.tail_patch.end());
                    require(
                        crc32c(z.tail) == f.tail_crc_after,
                        errc::corrupt,
                        "replayed native tail checksum mismatch"
                    );
                }
                z.state = static_cast<zone_state>(f.state_after);
                lazy.changed = lazy.changed || reset || !delta.tail_patch.empty() || f.tail_length_after != before;
            }
        );
    }

    static status sums(void* context, std::uint32_t zone, std::uint32_t first, std::span<const std::uint32_t> values)
    {
        auto& sink = self(context);
        return sink.guard(
            [&]
            {
                auto& a = *sink.array;
                a.index(checksum_index).tree->apply_deferred(a.checksum_changes(zone, first, values));
            }
        );
    }
};

void stripe_array::replay_journal()
{
    const auto descriptor = journal_descriptor();
    journal_reader reader(store_, descriptor, journal_.region_offset, options_.journal_cache_bytes);
    const auto found = reader.recover();
    journal_loss_ = found.merged.loss;
    if (journal_loss_ && !options_.accept_journal_loss)
    {
        value_or_throw(jf::check_loss(found.merged));
    }
    const auto limits = replay_limits();
    replay_sink_impl impl;
    impl.array = this;
    impl.tails.resize(zone_count_);
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        impl.tails[i].referenced = zones_[i].referenced.length != 0;
    }
    const jr::replay_sink sink{
        .state = replay_sink_impl::state,
        .band_owner = replay_sink_impl::band_owner,
        .zone = replay_sink_impl::zone,
        .sums = replay_sink_impl::sums,
        .context = &impl,
    };
    // payload() reads every byte it returns into the scratch first, so it is left uninitialized: most
    // assemblies apply nothing and need not pay for filling group_max_bytes.
    const auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(descriptor.group_max_bytes);
    const std::span<std::uint8_t> scratch(buffer.get(), descriptor.group_max_bytes);
    for (const auto& group : found.groups)
    {
        const auto applied = jr::apply(reader.payload(group, scratch), group.entry_count, limits, sink);
        if (impl.failure)
        {
            std::rethrow_exception(impl.failure);
        }
        value_or_throw(applied);
        // A band leaves one zone and joins another only across durable commits (B1).
        bands_.durable();
    }
    // Step 5: read the referenced record of every zone the journal did not replace, then apply its
    // append patches in order, checking each resulting CRC.
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        auto& lazy = impl.tails[i];
        auto& r = zones_[i];
        if (lazy.referenced)
        {
            auto tail = recover_tail(i, r.referenced);
            std::size_t at = 0;
            for (const auto& [length, checksum] : lazy.checks)
            {
                const auto grow = length - tail.size();
                tail.insert(
                    tail.end(),
                    lazy.patches.begin() + static_cast<std::ptrdiff_t>(at),
                    lazy.patches.begin() + static_cast<std::ptrdiff_t>(at + grow)
                );
                at += grow;
                require(crc32c(tail) == checksum, errc::corrupt, "replayed native tail patch checksum mismatch");
            }
            r.current.tail = std::move(tail);
        }
        if (lazy.changed)
        {
            // T2: the recovery checkpoint writes it to the slot the durable checkpoint does not reference.
            r.change_tail();
        }
    }
    count_zones();
    validate();
    bands_.durable();
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        zones_[i].commit();
    }
    dirty_zones_.clear();
    // The next epoch never reuses an LSN this one may have written (4.6 step 3).
    replayed_lsn_end_ = std::max(replayed_lsn_end_, found.next_free_lsn);
}

void stripe_array::recovery_checkpoint()
{
    // T2: tails the journal changed go to the slots the durable checkpoint does not reference, as
    // pages of the checkpoint that references them.
    publish();
}

void stripe_array::scrub_tails() const
{
    // Zones whose tail changed since the durable checkpoint, starting from the referenced record.
    std::map<std::uint32_t, byte_buffer> replayed;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& r = zones_[i];
        // Every member's copy of the referenced record, never compared with RAM bytes (N2).
        auto base = r.referenced.length ? recover_tail(i, r.referenced, true) : byte_buffer{};
        if (r.tail_changed)
        {
            replayed.emplace(i, std::move(base));
        }
        else
        {
            require(base == r.current.tail, errc::corrupt, "native tail differs from its referenced record");
        }
    }
    if (replayed.empty())
    {
        return;
    }
    // This epoch's committed tail changes in order, as replay applied them (4.6 steps 2-5). Replay
    // already checked them against the state; here they must rebuild the tail from the record alone.
    // A read-only assembly has no writer; its descriptor is still the replayed epoch's.
    const auto descriptor = journal_writer_ ? journal_writer_->descriptor() : journal_descriptor();
    journal_reader reader(store_, descriptor, journal_.region_offset, options_.journal_cache_bytes);
    const auto found = reader.recover();
    // A missing transaction is a lost group, not a tail mismatch; an assembly that accepted the loss
    // holds the state before the gap, which the groups before it rebuild.
    if (!journal_loss_)
    {
        value_or_throw(jf::check_loss(found.merged));
    }
    const auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(descriptor.group_max_bytes);
    const std::span<std::uint8_t> scratch(buffer.get(), descriptor.group_max_bytes);
    for (const auto& group : found.groups)
    {
        jf::entry_reader entries(reader.payload(group, scratch), group.entry_count);
        while (!entries.done())
        {
            const auto entry = value_or_throw(entries.next());
            if (entry.type != jf::entry_type::zone_delta)
            {
                continue;
            }
            const auto delta = value_or_throw(jf::decode_zone_delta(entry.body));
            const auto& f = delta.fields;
            const auto it = replayed.find(f.zone);
            if (it == replayed.end())
            {
                continue;
            }
            auto& tail = it->second;
            if (f.generation_after != f.generation_before || f.tail_offset == 0)
            {
                tail.clear();
            }
            require(tail.size() == f.tail_offset, errc::corrupt, "journal tail patch does not follow its record");
            tail.insert(tail.end(), delta.tail_patch.begin(), delta.tail_patch.end());
            require(crc32c(tail) == f.tail_crc_after, errc::corrupt, "journal tail patch checksum mismatch");
        }
        value_or_throw(entries.finish());
    }
    for (const auto& [zone, tail] : replayed)
    {
        require(
            tail == zones_[zone].current.tail,
            errc::corrupt,
            "committed journal patches do not reproduce the native tail"
        );
    }
}

void stripe_array::recover()
{
    if (durable_seq_ != completed_seq_)
    {
        // Never silently discard a completed request that no commit represents (4.7.1, J5a).
        poisoned_ = true;
        throw error(errc::invalid, "native recovery would discard completed requests");
    }
    journal_writer_.reset();
    decode();
    replay_journal();
}
} // namespace tau::shora
