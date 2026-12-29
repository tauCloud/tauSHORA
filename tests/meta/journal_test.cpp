// RFC 0023 S1-5: the journal runtime (rings, commits, epochs, recovery reads, scrub) and fault matrix F2,
// also under reorder seeds of the simulated I/O backend (S1-9).
#include <tau/shora/meta/journal.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <numeric>

namespace tau::shora::test
{
namespace
{
namespace jf = journal_format;

constexpr std::uint64_t f2_region = 128_KiB;
constexpr std::uint32_t f2_group_max = 32_KiB;
constexpr std::uint64_t data_block = 4_KiB;

// A zone_delta that owns its tail bytes, derived from `seed`.
struct owned_delta
{
    byte_buffer tail;
    jf::zone_delta delta;

    owned_delta(std::uint64_t seed, std::size_t patch)
        : tail(patch)
    {
        for (std::size_t i = 0; i < patch; ++i)
        {
            tail[i] = static_cast<std::uint8_t>(seed * 131 + i * 7 + (i >> 9));
        }
        delta.fields = {
            .zone = static_cast<std::uint32_t>(seed % 11),
            .generation_before = 3,
            .generation_after = 3,
            .state_after = 3,
            .band_after = static_cast<std::uint32_t>(seed % 5),
            .sealed_before = 1,
            .sealed_after = 1,
            .width = 3,
            .tail_offset = 0,
            .tail_length_after = static_cast<std::uint32_t>(patch),
            .tail_crc_after = crc32c(tail),
        };
        delta.tail_patch = tail;
    }
};

journal_transaction make_txn(std::uint64_t seed, const std::vector<std::size_t>& patches, std::uint32_t group_max)
{
    journal_transaction txn(group_max, 4_MiB);
    for (std::size_t i = 0; i < patches.size(); ++i)
    {
        const owned_delta d(seed * 16 + i, patches[i]);
        txn.add(d.delta);
    }
    return txn;
}

jf::journal_descriptor descriptor_for(
    const checkpoint_store& store,
    std::uint64_t region,
    std::uint32_t group_max,
    std::uint64_t epoch = 1,
    std::uint64_t next_lsn = 1
)
{
    return {
        .incarnation = journal_incarnation(store.incarnation()),
        .epoch = epoch,
        .next_lsn = next_lsn,
        .membership = store.membership_epoch(),
        .region_bytes = region,
        .group_max_bytes = group_max,
        .replicas = journal_replicas(store.config()),
    };
}

// The checkpoint payload of these tests: the journal descriptor plus how many transactions it covers.
byte_buffer encode_epoch(const jf::journal_descriptor& d, std::uint32_t covered)
{
    encoder e;
    e.u64(d.epoch);
    e.u64(d.next_lsn);
    e.u64(d.membership);
    e.u32(covered);
    return e.bytes;
}

std::pair<jf::journal_descriptor, std::uint32_t> decode_epoch(const checkpoint_store& store, std::uint64_t region)
{
    decoder dec{store.payload()};
    auto d = descriptor_for(store, region, f2_group_max);
    d.epoch = dec.u64();
    d.next_lsn = dec.u64();
    d.membership = dec.u64();
    const auto covered = dec.u32();
    dec.end();
    return {d, covered};
}

std::size_t count_trace(const simulation_scheduler& s, std::size_t from, const std::string& what)
{
    return static_cast<std::size_t>(std::count_if(
        s.trace.begin() + static_cast<std::ptrdiff_t>(from),
        s.trace.end(),
        [&](const auto& op) { return op.find(what) != std::string::npos; }
    ));
}

template <class F>
void check_throws_code(F&& f, errc code)
{
    bool thrown = false;
    try
    {
        f();
    }
    catch (const error& e)
    {
        thrown = e.code == code;
    }
    check(thrown, "operation should fail with the expected error code");
}

bool same_recovery(const journal_recovery& a, const journal_recovery& b)
{
    if (a.merged.end_lsn != b.merged.end_lsn || a.merged.stop_lsn != b.merged.stop_lsn
        || a.merged.durable_through != b.merged.durable_through || a.merged.loss != b.merged.loss
        || a.next_free_lsn != b.next_free_lsn || a.groups.size() != b.groups.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.groups.size(); ++i)
    {
        const auto& x = a.groups[i];
        const auto& y = b.groups[i];
        if (x.lsn != y.lsn || x.payload_crc != y.payload_crc || x.copy_count != y.copy_count || x.flags != y.flags)
        {
            return false;
        }
        for (std::size_t c = 0; c < x.copy_count; ++c)
        {
            if (x.copies[c].member != y.copies[c].member || x.copies[c].offset != y.copies[c].offset)
            {
                return false;
            }
        }
    }
    return true;
}

// A metadata member whose reads fail with errc::io on chosen 4 KiB blocks (latent sector errors).
class sector_error_device final : public storage_device
{
public:
    sector_error_device(std::shared_ptr<storage_device> inner, std::set<std::uint64_t> bad)
        : inner_(std::move(inner))
        , bad_(std::move(bad))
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

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        for (auto block : bad_)
        {
            require(block + 4_KiB <= offset || block >= offset + length, errc::io, "latent sector error");
        }
        return inner_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        inner_->write(offset, bytes);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        require(bytes.size() <= 2_MiB, errc::bounds, "Linux FUA limit");
        inner_->write_fua(offset, bytes);
    }

    void flush() override
    {
        inner_->flush();
    }

private:
    std::shared_ptr<storage_device> inner_;
    std::set<std::uint64_t> bad_;
};

void transaction_packing()
{
    check(journal_replicas({raid_layout::stripe, 3}).replicas == 1, "RAID0 keeps one journal copy");
    check(journal_replicas({raid_layout::raid6, 5}).replicas == 3, "RAID6 keeps three journal copies");
    check(
        journal_replicas({raid_layout::raid10, 4}).layout == jf::replica_layout::mirror_pairs,
        "RAID10 places both copies on one mirror pair"
    );
    const auto id = journal_incarnation("00112233-4455-6677-8899-aabbccddeeff");
    check(id[0] == 0x00 && id[1] == 0x11 && id[8] == 0x88 && id[15] == 0xff, "incarnation UUIDs decode to bytes");
    rejects([] { journal_incarnation("00112233-4455-6677-8899-aabbccddeefg"); });
    rejects([] { journal_incarnation("0011223344556677-8899-aabbccddeeff00"); });

    journal_transaction txn(8_KiB, 16_KiB);
    check(txn.empty() && txn.media_bytes() == 0, "a new transaction is empty");
    const owned_delta small(1, 3000);
    const owned_delta large(2, 8_KiB);
    txn.add(small.delta);
    txn.add(small.delta);
    txn.add(small.delta);
    check(txn.groups() == 2 && txn.entries(0) == 2 && txn.entries(1) == 1, "entries pack into groups in order");
    check(txn.media_bytes() == 12_KiB, "two entries fill one 8 KiB group, the third starts the next");
    std::size_t entries = 0;
    for (std::size_t g = 0; g < txn.groups(); ++g)
    {
        check(
            static_cast<bool>(jf::validate_payload(txn.payload(g), txn.entries(g))),
            "each group payload decodes alone"
        );
        entries += txn.entries(g);
    }
    check(entries == 3, "no entry is lost or split");
    check_throws_code([&] { txn.add(large.delta); }, errc::invalid);
    txn.add(small.delta);
    txn.add(small.delta);
    check_throws_code([&] { txn.add(small.delta); }, errc::no_space);
    check(txn.groups() == 3, "a refused entry leaves the transaction unchanged");
    txn.clear();
    check(txn.empty(), "clear empties the transaction");
}

void commit_costs()
{
    const std::vector<raid_config> configs{
        {raid_layout::stripe, 3},
        {raid_layout::mirror, 2},
        {raid_layout::raid5, 4},
        {raid_layout::raid6, 5},
        {raid_layout::raid10, 4}
    };
    for (const auto& config : configs)
    {
        test_rig rig(config, checkpoint_store::media_size + 512_KiB);
        auto store = rig.create();
        store.commit(byte_buffer(64, 1));
        journal j(descriptor_for(store, 256_KiB, 32_KiB), 0);
        const auto replicas = journal_replicas(config).replicas;
        for (std::uint64_t t = 0; t < 6; ++t)
        {
            const auto from = rig.scheduler->trace.size();
            std::size_t barriers = 0;
            auto txn = make_txn(t, {500 + 100 * t}, 32_KiB);
            j.commit(
                store,
                txn,
                [&]
                {
                    ++barriers;
                    check(count_trace(*rig.scheduler, from, ":fua:") == 0, "the barrier runs before any group write");
                    const std::array<std::uint32_t, 1> member{static_cast<std::uint32_t>(t % config.members)};
                    store.flush_members(member);
                }
            );
            // RFC 0023 S1-5 acceptance: one commit = `replicas` FUA writes + the barrier's flushes.
            check(barriers == 1, "a commit runs its barrier once");
            check(
                count_trace(*rig.scheduler, from, ":fua:") == replicas,
                "a one-group commit is `replicas` FUA writes"
            );
            check(count_trace(*rig.scheduler, from, ":flush") == 1, "a commit flushes only through its barrier");
            check(count_trace(*rig.scheduler, from, ":write:") == 0, "a commit issues no cached writes");
        }
        // A three-group transaction writes each involved member once.
        const auto from = rig.scheduler->trace.size();
        auto big = make_txn(9, {20000, 20000, 20000}, 32_KiB);
        check(big.groups() == 3, "three large entries need three groups");
        std::set<std::uint32_t> involved;
        for (std::uint64_t g = 0; g < 3; ++g)
        {
            for (std::uint32_t i = 0; i < replicas; ++i)
            {
                involved.insert(value_or_throw(jf::replica_slot(j.next_lsn() + g, i, journal_replicas(config))));
            }
        }
        j.commit(store, big, {});
        check(
            count_trace(*rig.scheduler, from, ":fua:") == involved.size(),
            "copies coalesce into one FUA write per member"
        );
        check(j.durable_lsn() == 9 && j.next_lsn() == 10, "LSNs advance by group");
        j.scrub(store);
        journal_reader reader(store, j.descriptor(), 0);
        const auto found = reader.recover();
        check(static_cast<bool>(jf::check_loss(found.merged)), "an intact log proves no loss");
        check(found.groups.size() == 9 && found.merged.end_lsn == 10, "recovery returns every committed group");
        byte_buffer scratch(32_KiB);
        for (std::uint64_t t = 0; t < 6; ++t)
        {
            const auto expected = make_txn(t, {500 + 100 * t}, 32_KiB);
            const auto& g = found.groups[t];
            check(g.copy_count == replicas && g.txn_end(), "every one-group transaction has all its copies");
            check(std::ranges::equal(reader.payload(g, scratch), expected.payload(0)), "payloads read back exactly");
        }
        for (std::size_t g = 0; g < 3; ++g)
        {
            check(found.groups[6 + g].txn_end() == (g == 2), "only the last group of a transaction ends it");
            check(
                std::ranges::equal(reader.payload(found.groups[6 + g], scratch), big.payload(g)),
                "group payloads match"
            );
        }
    }
}

void rings_and_epochs()
{
    test_rig rig({raid_layout::raid5, 3}, checkpoint_store::media_size + 256_KiB);
    auto store = rig.create();
    store.commit(byte_buffer(64, 1));
    journal j(descriptor_for(store, 64_KiB, 16_KiB), 0);
    check(!j.checkpoint_due(), "an empty ring needs no checkpoint");
    std::size_t committed = 0;
    for (std::uint64_t t = 0;; ++t)
    {
        auto txn = make_txn(t, {9000}, 16_KiB); // 12 KiB on two of three members
        if (!j.fits(txn))
        {
            const auto from = rig.scheduler->trace.size();
            bool barrier = false;
            check_throws_code([&] { j.commit(store, txn, [&] { barrier = true; }); }, errc::no_space);
            check(!barrier && rig.scheduler->trace.size() == from, "a refused transaction does nothing");
            check(!j.poisoned(), "running out of ring space does not poison");
            break;
        }
        j.commit(store, txn, {});
        ++committed;
        check(
            j.checkpoint_due() == (2 * std::max({j.used(0), j.used(1), j.used(2)}) >= 64_KiB),
            "half full rings are due"
        );
    }
    check(committed >= 6 && j.checkpoint_due(), "the rings filled up");
    check_throws_code([&] { j.restart_epoch(j.next_epoch(1, store.membership_epoch())); }, errc::invalid);
    auto stale = j.next_epoch(2, store.membership_epoch());
    stale.next_lsn = 1;
    check_throws_code([&] { j.restart_epoch(stale); }, errc::invalid);
    auto moved = j.next_epoch(2, store.membership_epoch());
    moved.region_bytes = 128_KiB;
    check_throws_code([&] { j.restart_epoch(moved); }, errc::invalid);

    // J4: a journal and a store that disagree on the epoch refuse to commit, writing nothing. First
    // restart_epoch without its checkpoint (as if the checkpoint commit had failed): the new epoch's
    // groups would overwrite acknowledged groups that the durable checkpoint still points at.
    {
        journal early(j.descriptor(), 0);
        early.restart_epoch(early.next_epoch(store.sequence() + 1, store.membership_epoch()));
        const auto from = rig.scheduler->trace.size();
        bool barrier = false;
        check_throws_code(
            [&] { early.commit(store, make_txn(50, {300}, 16_KiB), [&] { barrier = true; }); },
            errc::invalid
        );
        check(
            !barrier && rig.scheduler->trace.size() == from && !early.poisoned(),
            "restart before checkpoint is refused"
        );
    }

    // A checkpoint starts the next epoch; its rings restart at offset 0 over the old groups.
    const auto first = j.next_lsn();
    const auto next = j.next_epoch(store.sequence() + 1, store.membership_epoch());
    store.commit(encode_epoch(next, 0));
    {
        // Then a durable checkpoint that restart_epoch has not followed: groups in the old epoch would
        // be rejected at recovery.
        const auto from = rig.scheduler->trace.size();
        check_throws_code([&] { j.commit(store, make_txn(51, {300}, 16_KiB), {}); }, errc::invalid);
        check(rig.scheduler->trace.size() == from && !j.poisoned(), "checkpoint without restart is refused");
    }
    j.restart_epoch(next);
    check(j.used(0) == 0 && j.next_lsn() == first && j.durable_lsn() == first - 1, "a new epoch starts empty");
    j.commit(store, make_txn(100, {300}, 16_KiB), {});
    j.commit(store, make_txn(101, {300, 9000, 9000}, 16_KiB), {});
    j.scrub(store);
    journal_reader reader(store, j.descriptor(), 0);
    const auto found = reader.recover();
    check(found.groups.size() == 3 && found.groups[0].lsn == first, "only the new epoch's groups are recovered");
    check(found.next_free_lsn == j.next_lsn(), "the next free LSN follows the log");
    check(!found.merged.loss, "old-epoch groups beyond the new tail are not evidence of loss");

    // Poisoning: a failing barrier stops the commit before any group write, and later commits fail.
    const auto from = rig.scheduler->trace.size();
    check_throws_code(
        [&] { j.commit(store, make_txn(102, {300}, 16_KiB), [] { throw error(errc::io, "flush failed"); }); },
        errc::io
    );
    check(j.poisoned() && rig.scheduler->trace.size() == from, "a failed barrier writes no group");
    check(!store.writable(), "a failed barrier poisons the store");
    check_throws_code([&] { j.commit(store, make_txn(103, {300}, 16_KiB), {}); }, errc::io);
    check_throws_code([&] { j.restart_epoch(j.next_epoch(99, 0)); }, errc::io);

    // A FUA write error poisons the journal and the store.
    test_rig failing({raid_layout::mirror, 2}, checkpoint_store::media_size + 256_KiB);
    auto s2 = failing.create();
    s2.commit(byte_buffer(64, 1));
    journal j2(descriptor_for(s2, 64_KiB, 16_KiB), 0);
    failing.scheduler->plan = fault_plan{failing.scheduler->events + 1, fault_kind::io_error};
    check_throws_code([&] { j2.commit(s2, make_txn(1, {300}, 16_KiB), {}); }, errc::io);
    check(j2.poisoned() && !s2.writable(), "a failed replica write poisons the journal and the store");

    // A degraded store refuses commits without poisoning.
    rig.restart({1});
    auto degraded = checkpoint_store::assemble(rig.devices);
    journal j3(descriptor_for(degraded, 64_KiB, 16_KiB), 0);
    check_throws_code([&] { j3.commit(degraded, make_txn(1, {300}, 16_KiB), {}); }, errc::read_only);
    check(!j3.poisoned(), "a read-only store is refused before the commit starts");
}

void recovery_reads()
{
    test_rig rig({raid_layout::mirror, 2}, checkpoint_store::media_size + 4_MiB);
    auto store = rig.create();
    store.commit(byte_buffer(64, 1));
    journal j(descriptor_for(store, 4_MiB, 1_MiB), 0);
    std::vector<journal_transaction> txns;
    for (std::uint64_t t = 0; j.used(0) < 3_MiB; ++t)
    {
        txns.push_back(make_txn(t, {60000, 60000, 7000}, 1_MiB));
        j.commit(store, txns.back(), {});
    }
    const auto log = j.used(0);

    // A log that fits the cache: every chunk the scan reads is read once, and the merge's re-reads and
    // apply's payload reads come from memory.
    journal_reader cached(store, j.descriptor(), 0);
    const auto found = cached.recover();
    check(found.groups.size() == txns.size() && !found.merged.loss, "recovery returns the whole log");
    check(cached.counters().reads == 8 && cached.counters().bytes == 8_MiB, "each 1 MiB chunk is read once");
    byte_buffer scratch(1_MiB);
    for (std::size_t t = 0; t < txns.size(); ++t)
    {
        check(std::ranges::equal(cached.payload(found.groups[t], scratch), txns[t].payload(0)), "payloads match");
    }
    check(cached.counters().reads == 8, "apply reads are served from the retained chunks");

    // Without retained chunks, the merge re-reads the log once more through each member's stream chunk.
    journal_reader streaming(store, j.descriptor(), 0, 0);
    check(same_recovery(streaming.recover(), found), "the cache does not change the result");
    check(
        streaming.counters().bytes > 8_MiB && streaming.counters().bytes <= 8_MiB + 2 * log + 2_MiB,
        "streaming re-reads once"
    );
    // Two retained chunks per member: only the rest of the log is read twice.
    journal_reader partial(store, j.descriptor(), 0, 4_MiB);
    check(same_recovery(partial.recover(), found), "a partial cache does not change the result");
    check(
        partial.counters().bytes < streaming.counters().bytes && partial.counters().bytes >= 8_MiB,
        "retained chunks save re-reads"
    );

    // A latent sector error inside one copy: the chunk falls back to range reads, the damaged copy is
    // skipped, the other replica supplies the group, and scrub reports the bad copy.
    const auto victim = found.groups[2].copies[0];
    std::vector<std::shared_ptr<storage_device>> devices{
        std::make_shared<sector_error_device>(
            rig.devices[victim.member],
            std::set<std::uint64_t>{checkpoint_store::media_size + victim.offset + 8_KiB}
        ),
        rig.devices[1 - victim.member],
    };
    auto faulty = checkpoint_store::assemble(devices, false);
    journal_reader reader(faulty, j.descriptor(), 0);
    const auto damaged = reader.recover();
    check(damaged.groups.size() == found.groups.size() && !damaged.merged.loss, "one bad sector loses nothing");
    check(damaged.members[victim.member].damaged == 1, "the bad sector damages exactly one copy");
    check(damaged.groups[2].copy_count == 1, "the damaged copy is not used");
    check(std::ranges::equal(reader.payload(damaged.groups[2], scratch), txns[2].payload(0)), "the replica serves it");
    check_throws_code([&] { j.scrub(faulty); }, errc::corrupt);

    // A missing member: recovery merges the survivor; scrub reports the member unavailable.
    rig.restart({1});
    auto degraded = checkpoint_store::assemble(rig.devices, false);
    journal_reader survivor(degraded, j.descriptor(), 0);
    const auto alone = survivor.recover();
    check(alone.members[1].unavailable && alone.groups.size() == found.groups.size(), "one mirror recovers the log");
    check_throws_code([&] { j.scrub(degraded); }, errc::unavailable);
}

// --- F2 (RFC 0023 10.3): raw commits under faults ---------------------------------------------------

struct f2_plan
{
    std::vector<std::vector<std::size_t>> txns{{300}, {20000, 20000, 20000}, {5000, 5000}, {30000, 1000}, {100}};
    std::size_t restart_before = 3; // a checkpoint starts epoch 2 before this transaction
};

struct f2_outcome
{
    std::size_t acknowledged = 0;
    std::size_t attempted = 0;
};

byte_buffer data_bytes(std::size_t t)
{
    byte_buffer bytes(data_block, static_cast<std::uint8_t>(0x40 + t));
    return bytes;
}

// A bad sector outside the group but in its last read-ahead chunk
// forces the scanner and payload reader to retry the whole range.
void large_group()
{
    constexpr auto region = 12_MiB;
    constexpr auto group = 3_MiB;
    test_rig rig({raid_layout::mirror, 2}, checkpoint_store::media_size + region);
    const std::set<std::uint64_t> bad{checkpoint_store::media_size + group - 4_KiB};
    for (auto& dev : rig.devices)
    {
        dev = std::make_shared<sector_error_device>(dev, bad);
    }
    auto store = rig.create();
    store.commit(byte_buffer(64, 1));
    journal log(descriptor_for(store, region, group), 0);
    const auto txn = make_txn(1, {2_MiB + 512_KiB}, group);
    log.commit(store, txn, {});
    log.scrub(store);
    journal_reader reader(store, log.descriptor(), 0);
    const auto found = reader.recover();
    byte_buffer scratch(group);
    check(found.groups.size() == 1 && found.groups.front().copy_count == 2, "large group on both replicas");
    check(std::ranges::equal(reader.payload(found.groups.front(), scratch), txn.payload(0)), "large group fallback");
}

// Twelve groups, six per mirror or RAID5 member and nine per RAID6 member.
// The first 2 MiB piece ends inside the sixth group. Model each member's
// durable prefix from the submitted offsets, independently of the scanner.
void large_commit(raid_layout layout)
{
    constexpr auto region = 4_MiB;
    constexpr auto group = 384_KiB;
    constexpr auto base = checkpoint_store::media_size;
    const auto prefix = make_txn(1, {100}, group);
    journal_transaction large(group, 5_MiB);
    journal_transaction old(group, 5_MiB);
    for (unsigned i = 0; i < 12; ++i)
    {
        large.add(owned_delta(100 + i, group - 4_KiB).delta);
        old.add(owned_delta(200 + i, group - 4_KiB).delta);
    }
    check(large.groups() == 12 && large.media_bytes() == 12 * group, "large transaction geometry");
    const auto receives = [&](unsigned slot, unsigned lsn)
    {
        if (layout == raid_layout::raid10)
        {
            return slot % 2 == lsn % 2;
        }
        return (slot + 4 - lsn % 4) % 4 < (layout == raid_layout::raid6 ? 3U : 2U);
    };
    test_rig initial({layout, 4}, base + region + data_block);
    for (auto& dev : initial.devices)
    {
        dev = std::make_shared<sector_error_device>(dev, std::set<std::uint64_t>{});
    }
    {
        auto store = initial.create();
        store.commit(byte_buffer(64, 1));
        journal log(descriptor_for(store, region, group), 0);
        log.commit(store, prefix, {});
        log.commit(store, old, {});
        log.scrub(store);
        check(
            count_trace(*initial.scheduler, 0, ":fua:") == journal_replicas(initial.config).replicas + 8,
            "large commit takes two bounded FUA writes per member"
        );
    }
    // Leave valid older-epoch bytes in the unwritten suffix.
    for (auto kind : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::io_error})
    {
        for (unsigned cut = 0; cut < 12; ++cut)
        {
            test_rig rig(initial);
            auto store = checkpoint_store::assemble(rig.devices);
            store.commit(byte_buffer(64, 2));
            const auto descriptor = descriptor_for(store, region, group, store.sequence());
            journal log(descriptor, 0);
            log.commit(store, prefix, {});
            store.set_io(std::make_shared<io::engine>(io::backend::simulated, 73 + cut));
            for (unsigned m = 0; m < 4; ++m)
            {
                rig.devices[m]->write(base + region, data_bytes(m));
            }
            const auto start = rig.scheduler->events;
            constexpr auto tear = 64_KiB + 17;
            rig.scheduler->plan = fault_plan{start + cut, kind, tear};
            try
            {
                log.commit(store, large, [&] { store.flush_members(std::array{0U, 1U, 2U, 3U}); });
                check(false, "cut must interrupt a large commit");
            }
            catch (const power_cut_event&)
            {
                check(kind != fault_kind::io_error, "injected cut");
            }
            catch (const error& e)
            {
                check(kind == fault_kind::io_error && e.code == errc::io, "large commit reports member failure");
            }
            check(log.poisoned() && !store.writable() && log.next_lsn() == 2, "failed commit is fenced");
            if (kind == fault_kind::io_error)
            {
                continue;
            }
            std::array<std::size_t, 4> written{};
            for (unsigned i = 4; i <= cut; ++i)
            {
                const auto& op = rig.scheduler->trace.at(start + i);
                const auto m = static_cast<unsigned>(op.at(5) - '0');
                const auto offset = base + (receives(m, 1) ? data_block : 0) + written.at(m);
                check(
                    op == "disk-" + std::to_string(m) + ":fua:" + std::to_string(offset),
                    "FUA pieces follow each member's chain"
                );
                const auto total = (layout == raid_layout::raid6 ? 9 : 6) * group;
                auto bytes = std::min<std::size_t>(2_MiB, total - written[m]);
                if (i == cut && kind != fault_kind::crash_after)
                {
                    bytes = kind == fault_kind::torn ? tear : 0;
                }
                written[m] += bytes;
            }
            bool complete = true;
            std::array<std::size_t, 4> needed{};
            for (unsigned lsn = 2; lsn <= 13; ++lsn)
            {
                bool present = false;
                for (unsigned m = 0; m < 4; ++m)
                {
                    if (receives(m, lsn))
                    {
                        needed[m] += group;
                        present |= written[m] >= needed[m];
                    }
                }
                complete &= present;
            }
            for (unsigned mask = 0; mask < 16; ++mask)
            {
                test_rig image(rig);
                for (unsigned m = 0; m < 4; ++m)
                {
                    const auto policy = mask & (1U << m) ? power_cut_policy::persist_all : power_cut_policy::drop_all;
                    rig.simulated[m]->cut_into(*image.media[m], policy, 0);
                }
                auto reboot = checkpoint_store::assemble(image.devices, false);
                journal_reader reader(reboot, descriptor, 0);
                const auto found = reader.recover();
                check(
                    !found.merged.loss && found.groups.size() == (complete ? 13 : 1),
                    "replay exposes exactly the complete transactions"
                );
                byte_buffer scratch(group);
                for (std::size_t i = 0; i < found.groups.size(); ++i)
                {
                    const auto& g = found.groups[i];
                    check(
                        g.lsn == i + 1 && g.txn_end() == (i == 0 || i == 12)
                            && std::ranges::equal(
                                reader.payload(g, scratch),
                                i ? large.payload(i - 1) : prefix.payload(0)
                            ),
                        "exact transaction payloads and boundaries"
                    );
                }
                for (unsigned m = 0; m < 4; ++m)
                {
                    check(
                        found.members[m].scan.resyncs == 0 && found.next_free_lsn > found.members[m].last_lsn,
                        "a prefix preserves the chain and consumes its LSNs"
                    );
                    if (complete)
                    {
                        check(
                            reboot.read_auxiliary(m, region, data_block) == data_bytes(m),
                            "data precedes publication"
                        );
                    }
                }
            }
        }
    }
}

// Runs the F2 workload until it completes or the first failure (power cut or injected error). After an
// injected I/O error, checks that the failed step poisoned what it must. With a reorder seed the store's
// I/O runs on the simulated backend (S1-9), which executes each barrier's flushes, here of every member,
// and each commit's FUA writes in a seeded order.
f2_outcome run_f2(test_rig& rig, const f2_plan& plan, std::optional<std::uint64_t> reorder = {})
{
    enum class step : std::uint8_t
    {
        data,
        checkpoint,
        commit
    };
    f2_outcome out;
    std::optional<checkpoint_store> store;
    std::optional<journal> j;
    auto at = step::data;
    try
    {
        store.emplace(checkpoint_store::assemble(rig.devices));
        if (reorder)
        {
            store->set_io(std::make_shared<io::engine>(io::backend::simulated, *reorder));
        }
        j.emplace(decode_epoch(*store, f2_region).first, 0);
        for (std::size_t t = 0; t < plan.txns.size(); ++t)
        {
            out.attempted = t + 1;
            if (t == plan.restart_before)
            {
                at = step::checkpoint;
                const auto next = j->next_epoch(store->sequence() + 1, store->membership_epoch());
                store->commit(encode_epoch(next, static_cast<std::uint32_t>(t)));
                j->restart_epoch(next);
            }
            // The data the transaction references (J1): a cached write that only the barrier persists.
            at = step::data;
            const auto member = static_cast<std::uint32_t>(t % rig.config.members);
            rig.devices[member]->write(checkpoint_store::media_size + f2_region + t * data_block, data_bytes(t));
            std::vector<std::uint32_t> flushed{member};
            if (reorder)
            {
                flushed.resize(rig.config.members);
                std::iota(flushed.begin(), flushed.end(), 0U);
            }
            at = step::commit;
            j->commit(*store, make_txn(t, plan.txns[t], f2_group_max), [&] { store->flush_members(flushed); });
            out.acknowledged = t + 1;
        }
    }
    catch (const power_cut_event&)
    {
    }
    catch (const error& e)
    {
        // An injected I/O error ends the workload like a crash; nothing after it is acknowledged.
        check(e.code == errc::io && store && j, "F2: only injected I/O errors fail the workload");
        if (at != step::data)
        {
            check(!store->writable(), "F2: a failed checkpoint, barrier or FUA write poisons the store");
        }
        if (at == step::commit)
        {
            check(j->poisoned(), "F2: a failed commit poisons the journal");
            check_throws_code([&] { j->commit(*store, make_txn(99, {100}, f2_group_max), {}); }, errc::io);
        }
    }
    return out;
}

// Recovers `rig` (members in `lost` missing) and checks the F2 oracle.
void check_f2(test_rig& rig, const std::set<std::uint32_t>& lost, const f2_plan& plan, const f2_outcome& outcome)
{
    rig.restart(lost);
    auto store = checkpoint_store::assemble(rig.devices, false);
    const auto [descriptor, covered] = decode_epoch(store, f2_region);
    const auto events = rig.scheduler->events;
    journal_reader reader(store, descriptor, 0);
    const auto found = reader.recover();
    check(static_cast<bool>(jf::check_loss(found.merged)), "F2: no acknowledged transaction is proven lost");
    check(found.next_free_lsn >= found.merged.stop_lsn, "F2: the next epoch's LSNs start past the merged log");
    for (const auto& m : found.members)
    {
        check(found.next_free_lsn > m.last_lsn, "F2: the next epoch's LSNs start past every scanned record");
    }
    // Map the recovered groups onto the plan: whole transactions in order from the epoch's first one.
    std::size_t t = covered;
    std::size_t g = 0;
    std::uint64_t lsn = descriptor.next_lsn;
    byte_buffer scratch(f2_group_max);
    for (const auto& group : found.groups)
    {
        check(t < plan.txns.size() && group.lsn == lsn++, "F2: recovered groups follow the plan");
        const auto txn = make_txn(t, plan.txns[t], f2_group_max);
        check(std::ranges::equal(reader.payload(group, scratch), txn.payload(g)), "F2: recovered payloads are exact");
        check(group.txn_end() == (g + 1 == txn.groups()), "F2: transaction boundaries are exact");
        if (++g == txn.groups())
        {
            ++t;
            g = 0;
        }
    }
    check(g == 0, "F2: no partial transaction is recovered");
    check(t >= outcome.acknowledged && t <= outcome.attempted, "F2: recovered >= last acknowledged");
    // J1: the data of every recovered transaction is durable.
    for (std::size_t i = 0; i < t; ++i)
    {
        const auto member = static_cast<std::uint32_t>(i % rig.config.members);
        if (!lost.contains(member))
        {
            check(
                store.read_auxiliary(member, f2_region + i * data_block, data_block) == data_bytes(i),
                "F2: a recovered transaction's data is durable (J1)"
            );
        }
    }
    journal_reader again(store, descriptor, 0);
    check(same_recovery(again.recover(), found), "F2: repeated scans are identical");
    check(rig.scheduler->events == events, "F2: recovery writes nothing");
}

// Loss sets within the failure budget chosen by `seed`: parity() members, or for RAID10 one member of
// every mirror pair.
std::set<std::uint32_t> seeded_loss(const raid_config& config, std::uint64_t seed)
{
    std::set<std::uint32_t> lost;
    auto state = seed * 0x9e3779b97f4a7c15ULL + 1;
    auto next = [&]
    {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    if (config.layout == raid_layout::raid10 && seed % 2 == 1)
    {
        for (std::uint32_t pair = 0; pair < config.members / 2; ++pair)
        {
            lost.insert(pair + (next() % 2) * (config.members / 2));
        }
        return lost;
    }
    while (lost.size() < config.parity())
    {
        lost.insert(static_cast<std::uint32_t>(next() % config.members));
    }
    return lost;
}
} // namespace

void journal_runtime_tests()
{
    transaction_packing();
    commit_costs();
    rings_and_epochs();
    recovery_reads();
    large_group();
    for (auto layout : {raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        large_commit(layout);
    }
}

// F2 (S1-5). With `reorder`, F2 again under 16 reorder seeds of the simulated I/O backend (S1-9): every
// loss seed, but persist_all dropped and one media seed per seeded policy.
void journal_runtime_faults(unsigned layout, bool reorder)
{
    const std::vector<raid_config> configs{
        {raid_layout::stripe, 3},
        {raid_layout::mirror, 2},
        {raid_layout::raid5, 3},
        {raid_layout::raid5, 4},
        {raid_layout::raid6, 4},
        {raid_layout::raid6, 5},
        {raid_layout::raid10, 4}
    };
    const auto config = configs.at(layout);
    const f2_plan plan;
    test_rig base(config, checkpoint_store::media_size + f2_region + 8 * data_block);
    {
        auto store = base.create();
        store.commit(encode_epoch(descriptor_for(store, f2_region, f2_group_max, store.sequence() + 1), 0));
    }

    struct fault
    {
        fault_kind kind;
        std::size_t tear;
    };

    const std::vector<fault> faults{
        {fault_kind::crash_before, 0},
        {fault_kind::crash_after, 0},
        {fault_kind::torn, 511},
        {fault_kind::torn, 4096 + 511},
        {fault_kind::dropped, 0},
        {fault_kind::io_error, 0}
    };
    const std::vector<power_cut_policy> policies =
        reorder ? std::vector{power_cut_policy::drop_all, power_cut_policy::prefix, power_cut_policy::random_subset}
                : std::vector{
                      power_cut_policy::drop_all,
                      power_cut_policy::persist_all,
                      power_cut_policy::prefix,
                      power_cut_policy::random_subset
                  };
    std::vector<std::optional<std::uint64_t>> orders{std::nullopt};
    if (reorder)
    {
        orders.clear();
        for (std::uint64_t seed = 0; seed < 16; ++seed)
        {
            orders.emplace_back(seed);
        }
    }
    std::size_t scenarios = 0;
    std::size_t events = 0;
    for (const auto& order : orders)
    {
        test_rig control(base);
        check(
            run_f2(control, plan, order).acknowledged == plan.txns.size(),
            "F2: the workload completes without faults"
        );
        events = control.scheduler->events;
        for (const auto& f : faults)
        {
            for (std::size_t point = 0; point < events; ++point)
            {
                test_rig cut(base);
                cut.scheduler->plan = fault_plan{point, f.kind, f.tear};
                const auto outcome = run_f2(cut, plan, order);
                const bool cached =
                    std::ranges::any_of(cut.simulated, [](const auto& d) { return d && !d->unpersisted().empty(); });
                for (auto policy : policies)
                {
                    // Without cached writes every policy and seed leaves the same media; only the loss sets differ.
                    const bool seeded_media =
                        cached && (policy == power_cut_policy::prefix || policy == power_cut_policy::random_subset);
                    if (!cached && policy != power_cut_policy::drop_all)
                    {
                        continue;
                    }
                    // Seeded media: 8 seeds, each also the loss seed; under reorder one media seed with
                    // every loss seed. Otherwise one image and loss seeds 0..7.
                    const std::uint64_t media_seeds = seeded_media && !reorder ? 8 : 1;
                    const bool paired = seeded_media && !reorder;
                    for (std::uint64_t media = 0; media < media_seeds; ++media)
                    {
                        test_rig shared(cut);
                        shared.apply_cut(cut, policy, media);
                        std::set<std::set<std::uint32_t>> done;
                        for (std::uint64_t seed = paired ? media : 0; seed < (paired ? media + 1 : 8); ++seed)
                        {
                            for (const auto& lost : {std::set<std::uint32_t>{}, seeded_loss(config, seed)})
                            {
                                if (done.insert(lost).second)
                                {
                                    check_f2(shared, lost, plan, outcome);
                                    ++scenarios;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    check(scenarios > events * faults.size() * orders.size(), "F2: the matrix covers its scenarios");
}
} // namespace tau::shora::test
