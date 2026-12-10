// The native array's use of the metadata journal (RFC 0023 4.4-4.7, S1-7c): one transaction of zone
// deltas per committed request, replay at assembly, and the recovery checkpoint that starts a new
// epoch on every writable assembly (J4) and after every maintenance publication (J5c).
#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <exception>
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
    // Before S1-7d every delta carries the whole tail (T3), so replay never needs a tail slot for a
    // zone the journal touched.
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
                    .tail_offset = 0,
                    .tail_length_after = static_cast<std::uint32_t>(z.tail.size()),
                    .tail_crc_after = crc32c(z.tail),
                },
            .sums = {},
            .tail_patch = z.tail,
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
    // Every write a delta references (stripes, tail records) was made durable before it completed,
    // so the barrier has nothing left to flush (J1).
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
    stripe_array* array = nullptr;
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

    static status state(void* context, std::uint32_t zone, jr::zone_state& out)
    {
        const auto& z = self(context).array->zones_[zone].current;
        out = {
            .generation = z.generation,
            .sealed = static_cast<std::uint32_t>(z.sealed),
            .band = z.band,
            .tail_length = static_cast<std::uint32_t>(z.tail.size()),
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
                auto& r = a.zones_[f.zone];
                auto& z = r.current;
                if (f.generation_after != f.generation_before)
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
                z.tail.resize(f.tail_offset);
                z.tail.insert(z.tail.end(), delta.tail_patch.begin(), delta.tail_patch.end());
                require(crc32c(z.tail) == f.tail_crc_after, errc::corrupt, "replayed native tail checksum mismatch");
                z.state = static_cast<zone_state>(f.state_after);
                if (!z.tail.empty())
                {
                    // The version its per-request record took (T2); the recovery checkpoint rewrites
                    // that slot, since a later uncommitted request may have overwritten it.
                    z.tail_version = checked_add(r.committed_tail_version, 1);
                }
                r.replayed_tail = true;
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
    count_zones();
    validate();
    bands_.durable();
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        zones_[i].commit();
    }
    dirty_zones_.clear();
    // The next epoch never reuses an LSN this one may have written (4.6 step 3).
    journal_.next_lsn = std::max(journal_.next_lsn, found.next_free_lsn);
}

void stripe_array::recovery_checkpoint()
{
    // T2: a tail the journal supplied is written with the next version, to the slot the durable
    // checkpoint does not reference, as part of the checkpoint that references it.
    std::vector<byte_buffer> records;
    records.reserve(zone_count_); // pages view these buffers
    std::vector<checkpoint_store::auxiliary_page> pages;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        auto& r = zones_[i];
        if (r.replayed_tail && !r.current.tail.empty())
        {
            records.push_back(encode_tail(i, r.current.generation, r.current.tail_version, r.current.tail));
            pages.push_back({tail_offset(i, r.current.tail_version), records.back()});
        }
    }
    store_.publish_with_pages(pages, [&] { publish(); });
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
