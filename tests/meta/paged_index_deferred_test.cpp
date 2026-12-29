// RFC 0023 S1-6: deferred paged_index publication (overlay, capture, checkpoint_durable, J6, the dirty
// limit), the index part of fault matrix F5, and a golden digest of immediate-mode media.
#include "../support/cases.hpp"
#include "../support/dense_index.hpp"

#include <random>

#include <sys/syscall.h>

namespace
{
// While set, getrandom() returns a fixed sequence, so UUIDs (and so media) are deterministic.
std::atomic<bool> fixed_random{false};
std::uint64_t random_state = 0;
} // namespace

// Interposes the C library's getrandom for the whole test binary; it forwards to the kernel unless a
// golden-media case asks for the fixed sequence.
extern "C" ssize_t getrandom(void* buffer, std::size_t length, unsigned flags)
{
    if (!fixed_random.load())
    {
        return syscall(SYS_getrandom, buffer, length, flags);
    }
    auto* out = static_cast<unsigned char*>(buffer);
    for (std::size_t i = 0; i < length; ++i)
    {
        random_state = random_state * 6364136223846793005ULL + 1442695040888963407ULL;
        out[i] = static_cast<unsigned char>(random_state >> 56);
    }
    return static_cast<ssize_t>(length);
}

namespace tau::shora::test
{
namespace
{
using payload_map = std::map<std::uint64_t, paged_index::index_payload>;

template <class F>
void refuses(errc code, F&& f)
{
    bool refused = false;
    try
    {
        std::forward<F>(f)();
    }
    catch (const error& e)
    {
        refused = e.code == code;
    }
    check(refused, "operation should fail with the expected code");
}

// An embedded index on its own store whose payload is the index root, as a native array embeds it.
struct deferred_rig
{
    test_rig rig;
    std::uint32_t limit;
    std::unique_ptr<checkpoint_store> store;
    std::unique_ptr<paged_index> index;

    deferred_rig(raid_config config, std::uint64_t key_limit, std::uint32_t pages, std::uint32_t dirty_limit)
        : rig(config, checkpoint_store::media_size + std::size_t{pages} * paged_index::page_size)
        , limit(dirty_limit)
        , store(std::make_unique<checkpoint_store>(rig.create()))
    {
        index = std::make_unique<paged_index>(*store, paged_index::page_arena{0, key_limit, pages, 8}, publisher());
        index->set_publication(index_publication::deferred, limit);
    }

    paged_index::root_publisher publisher()
    {
        return [this](const byte_buffer& root) { store->commit(root); };
    }

    paged_index::index_capture capture()
    {
        return value_or_throw(index->capture(store->sequence() + 1));
    }

    // A checkpoint as the native engine runs it: the pages, then the certificate with the root. Tests
    // cannot reach publish_with_pages, which does the same in one call.
    void write_pages(const paged_index::index_capture& captured)
    {
        store->write_verified_pages(captured.pages);
    }

    void commit(const paged_index::index_capture& captured)
    {
        store->commit(captured.root);
        index->checkpoint_durable(captured);
    }

    void checkpoint()
    {
        auto captured = capture();
        write_pages(captured);
        commit(captured);
    }

    // A power cut (by default nothing cached survives): only the media remain, and the index reopens
    // from the durable root.
    void reopen(bool allow_writes = true, power_cut_policy policy = power_cut_policy::drop_all, std::uint64_t seed = 0)
    {
        index.reset();
        store.reset();
        rig.apply_cut(rig, policy, seed);
        store = std::make_unique<checkpoint_store>(checkpoint_store::assemble(rig.devices, allow_writes));
        index = std::make_unique<paged_index>(*store, 0, store->payload(), publisher(), 8);
        index->set_publication(index_publication::deferred, limit);
    }
};

std::vector<std::uint32_t> slots_of(const paged_index::index_capture& captured)
{
    std::vector<std::uint32_t> out;
    out.reserve(captured.pages.size());
    for (const auto& page : captured.pages)
    {
        out.push_back(static_cast<std::uint32_t>(page.offset / paged_index::page_size));
    }
    return out;
}

void apply(paged_index& index, std::initializer_list<paged_index::index_change> changes)
{
    index.apply_deferred(std::span(changes.begin(), changes.size()));
}

void replay(paged_index& index, std::initializer_list<paged_index::index_change> changes)
{
    index.apply_deferred(std::span(changes.begin(), changes.size()), {}, deferred_source::replay);
}

void paired_lookup()
{
    using pair = paged_index::index_pair;
    deferred_rig r({raid_layout::mirror, 2}, 129, 32, 16);
    const auto a = index_value(1);
    const auto b = index_value(2);
    const auto c = index_value(3);
    auto& index = *r.index;
    check(!index.get_pair(62), "empty index has no record");
    refuses(errc::bounds, [&] { index.get_pair(128); });
    refuses(errc::bounds, [&] { index.get_pair(UINT64_MAX); });
    refuses(errc::invalid, [&] { index.get_pair(63); });
    apply(index, {{62, a}, {65, b}});
    check(!index.get_pair(62) && !index.get_pair(64), "both halves must be present");
    apply(index, {{63, b}, {64, a}});
    check(index.get_pair(62) == pair{a, b} && index.get_pair(64) == pair{a, b}, "both sides of a leaf boundary");
    refuses(errc::invalid, [&] { index.get_pair(63); });
    auto capture = r.capture();
    r.write_pages(capture);
    apply(index, {{63, c}, {64, std::nullopt}});
    check(index.get_pair(62) == pair{a, c} && !index.get_pair(64), "in-flight overlay wins over captured values");
    r.commit(capture);
    check(index.get_pair(62) == pair{a, c} && !index.get_pair(64), "checkpoint keeps both newer overlay edits");
    r.reopen(false);
    check(r.index->get_pair(62) == pair{a, b}, "cut keeps only the durable pair");
    const auto warm = r.index->stats();
    check(r.index->get_pair(62) == pair{a, b}, "read a cached durable pair");
    const auto after = r.index->stats();
    check(
        after.reads == warm.reads && after.hits - warm.hits == warm.height + 1U,
        "one root-to-leaf path for both keys"
    );
    replay(*r.index, {{62, std::nullopt}, {65, c}});
    check(!r.index->get_pair(62) && r.index->get_pair(64) == pair{a, c}, "read-only replay shadows both leaves");
}

void dense_checksum_recovery()
{
    const auto g = dense_index::calibrate(4, 96);
    test_rig rig(dense_index::layout, g.bytes());
    {
        auto store = rig.create();
        const auto progress = dense_index::populate(store, g, [](const dense_index::progress&) {});
        check(progress.checkpoints > 2 && progress.entries == g.keys, "dense index did not rotate checkpoints");
    }

    // Reopen without a warm index, then exercise an interrupted rewrite
    // of the last leaf at full key occupancy.
    const auto open = [&](test_rig& media, bool writable, auto run)
    {
        auto store = checkpoint_store::assemble(media.devices, writable);
        paged_index index(store, 0, store.payload(), [&](const byte_buffer& root) { store.commit(root); }, g.cache);
        index.set_publication(index_publication::deferred, g.dirty);
        run(store, index);
    };
    const auto original = [&](checkpoint_store&, paged_index& index) { dense_index::verify(index, g.keys, true); };
    const auto update = [&](checkpoint_store& store, paged_index& index)
    {
        apply(index, {{g.keys - 1, dense_index::value(g.keys - 1)}});
        auto capture = value_or_throw(index.capture(store.sequence() + 1));
        store.write_verified_pages(capture.pages);
        return capture;
    };

    test_rig torn(rig);
    bool cut = false;
    try
    {
        open(
            torn,
            true,
            [&](checkpoint_store& store, paged_index& index)
            {
                torn.scheduler->plan = fault_plan{torn.scheduler->events, fault_kind::torn, 1024};
                update(store, index);
            }
        );
    }
    catch (const power_cut_event&)
    {
        cut = true;
    }
    check(cut, "dense checksum fault missed the write");
    auto interrupted = torn.fork(power_cut_policy::persist_all);
    open(interrupted, false, original);

    std::uint64_t offset = 0;
    open(
        rig,
        true,
        [&](checkpoint_store& store, paged_index& index)
        {
            auto capture = update(store, index);
            auto uncertified = rig.fork(power_cut_policy::persist_all);
            open(uncertified, false, original);
            offset = checkpoint_store::media_size + capture.pages.front().offset;
            store.commit(capture.root);
            index.checkpoint_durable(capture);
        }
    );

    // One damaged replica permits read recovery but must fail a strict
    // scrub. Losing all copies of the reachable page must fail assembly.
    rig.media.front()->bytes.at(offset) ^= 1;
    rig.restart();
    open(
        rig,
        false,
        [&](checkpoint_store&, paged_index& index)
        {
            check(index.get(g.keys - 1) == dense_index::value(g.keys - 1), "lost the certified replacement");
            rejects([&] { index.scrub(); });
        }
    );
    for (std::size_t i = 1; i < rig.media.size(); ++i)
    {
        rig.media[i]->bytes.at(offset) ^= 1;
    }
    rig.restart();
    refuses(errc::unavailable, [&] { open(rig, false, [](checkpoint_store&, paged_index&) {}); });
}

void deferred_api_rules()
{
    test_rig standalone(
        {raid_layout::mirror, 2},
        checkpoint_store::media_size + std::size_t{16} * paged_index::page_size
    );
    paged_index own(standalone.create(), 4096, 16, 1);
    rejects([&] { own.set_publication(index_publication::deferred); });
    check(!own.capture(1).has_value(), "an immediate index has nothing to capture");
    rejects([&] { apply(own, {{1, index_value(1)}}); });

    deferred_rig r({raid_layout::raid5, 3}, 4096, 32, 16);
    auto& index = *r.index;
    refuses(errc::bounds, [&] { index.set_publication(index_publication::deferred, 3); });
    refuses(errc::bounds, [&] { index.set_publication(index_publication::deferred, 33); });
    index.set_publication(index_publication::deferred, 0);
    index.set_publication(index_publication::deferred, 16);
    rejects([&] { index_apply(index, {{1, index_value(1)}}); });
    check(!index.checkpoint_due() && index.dirty_pages() == 0, "a clean overlay is not due");
    const auto events = r.rig.scheduler->events;
    apply(index, {{0, index_value(1)}, {64, index_value(2)}, {128, index_value(3)}});
    check(index.dirty_pages() == 4, "a root and three leaves are dirty");
    check(
        !index.checkpoint_due() && !index.checkpoint_due(0, 5) && index.checkpoint_due(0, 4)
            && index.checkpoint_due(100, 4),
        "the page target applies to a contiguous overlay independently of the run target"
    );
    index.apply_deferred({}, byte_buffer{1, 2, 3});
    check(!index.checkpoint_due(0, 5), "context-only bytes do not consume a page in the capture");
    check(
        r.rig.scheduler->events == events && index.dirty_pages() == 5 && index.stats().entries == 3
            && index.get(64) == index_value(2) && index.context() == byte_buffer{1, 2, 3},
        "deferred changes and the context are visible at once, dirty, and write nothing"
    );
    rejects([&] { apply(index, {{1, index_value(1)}, {1, index_value(2)}}); });
    rejects([&] { apply(index, {{4096, index_value(1)}}); });
    rejects([&] { index.apply_deferred({}); });
    rejects([&] { index.set_publication(index_publication::immediate); });
    rejects([&] { (void)index.repair_membership_step(); });
    check(!index.capture(r.store->sequence()).has_value(), "a capture needs the next sequence");
    check(!index.capture(r.store->sequence() + 2).has_value(), "a capture cannot skip a sequence");
    check(index.dirty_pages() == 5 && index.get(0) == index_value(1), "rejected requests change nothing");

    // One capture at a time; a failed checkpoint is abandoned explicitly.
    auto first = r.capture();
    r.write_pages(first);
    check(!index.capture(r.store->sequence() + 1).has_value(), "a second capture waits for the first");
    rejects([&] { index.abandon_capture(first.id + 1); });
    index.abandon_capture(first.id);
    auto second = r.capture();
    r.write_pages(second);
    r.commit(second);
    check(index.dirty_pages() == 0 && second.retire.empty(), "an abandoned capture leaves nothing behind");
    index.scrub();
    r.reopen();
    check(
        r.index->get(0) == index_value(1) && r.index->get(128) == index_value(3) && r.index->get(1) == std::nullopt
            && r.index->context() == byte_buffer{1, 2, 3} && r.index->stats().entries == 3,
        "the durable capture reopens from media"
    );
    r.index->apply_deferred({}, byte_buffer{4});
    check(r.index->dirty_pages() == 1, "a context-only change is dirty");
    rejects([&] { r.index->set_publication(index_publication::immediate); });
    r.checkpoint();
    r.index->set_publication(index_publication::immediate);
    index_apply(*r.index, {{1, index_value(9)}});
    check(
        r.index->get(1) == index_value(9) && r.index->context() == byte_buffer{4},
        "a clean deferred index returns to immediate publication"
    );

    // A read-only assembly replays into the overlay without writing.
    r.reopen(false);
    replay(*r.index, {{0, std::nullopt}});
    check(r.index->get(0) == std::nullopt && r.index->get(1) == index_value(9), "read-only replay overlay");
}

// Endings of a capture other than checkpoint_durable or a valid abandon poison the index.
void deferred_capture_endings()
{
    {
        // The checkpoint committed, but the index was never told: the next capture would reuse the
        // pages of the live tree, so it poisons instead.
        deferred_rig r({raid_layout::mirror, 2}, 4096, 32, 16);
        apply(*r.index, {{0, index_value(1)}, {64, index_value(2)}});
        auto captured = r.capture();
        r.write_pages(captured);
        r.store->commit(captured.root);
        apply(*r.index, {{128, index_value(3)}});
        auto next = r.index->capture(r.store->sequence() + 1);
        check(!next.has_value() && next.code() == errc::unavailable, "an unacknowledged commit is detected");
        rejects([&] { r.index->get(0); });
        refuses(errc::unavailable, [&] { r.index->get_pair(0); });
        rejects([&] { r.index->abandon_capture(captured.id); });
        r.reopen();
        check(
            r.index->get(0) == index_value(1) && r.index->get(64) == index_value(2)
                && r.index->get(128) == std::nullopt,
            "the committed capture reopens"
        );
        r.index->scrub();
    }
    {
        deferred_rig r({raid_layout::mirror, 2}, 4096, 32, 16);
        apply(*r.index, {{0, index_value(1)}});
        auto captured = r.capture();
        r.write_pages(captured);
        r.store->commit(captured.root);
        refuses(errc::invalid, [&] { r.index->abandon_capture(captured.id); });
        rejects([&] { r.index->get(0); });
    }
    {
        deferred_rig r({raid_layout::mirror, 2}, 4096, 32, 16);
        apply(*r.index, {{0, index_value(1)}});
        auto captured = r.capture();
        refuses(errc::invalid, [&] { r.index->checkpoint_durable(captured); });
        rejects([&] { r.index->get(0); });
        rejects([&] { apply(*r.index, {{1, index_value(1)}}); });
    }
}

// J6: a slot retired while checkpoint N is in flight is freed only once checkpoint N+1 is durable.
void deferred_slot_retirement()
{
    deferred_rig r({raid_layout::raid6, 4}, 4096, 32, 16);
    auto& index = *r.index;
    apply(index, {{0, index_value(1)}, {64, index_value(2)}, {128, index_value(3)}});
    auto a = r.capture();
    check(a.pages.size() == 4 && a.retire.empty(), "the first capture writes the root and three leaves");
    r.write_pages(a);
    r.commit(a);
    const auto written_a = slots_of(a);
    const std::set<std::uint32_t> tree_a(written_a.begin(), written_a.end());

    apply(index, {{0, index_value(4)}});
    auto n = r.capture();
    r.write_pages(n);
    index.scrub();
    // In flight: leaf 1 (clean in N) and leaf 0 (captured by N) change again.
    apply(index, {{64, index_value(5)}, {0, index_value(6)}});
    check(index.get(0) == index_value(6) && index.dirty_pages() == 3, "the overlay keeps both generations");
    r.commit(n);
    check(index.dirty_pages() == 3, "nodes changed while N was in flight stay dirty");
    std::set<std::uint32_t> tree_n = tree_a;
    for (auto slot : n.retire)
    {
        check(tree_n.erase(slot) == 1, "N retires pages of the durable tree");
    }
    for (auto slot : slots_of(n))
    {
        check(tree_n.insert(slot).second, "N writes only free slots");
    }

    auto next = r.capture();
    check(next.retire.size() == 3 && next.pages.size() == 3, "N+1 replaces the root and both leaves");
    for (auto slot : next.retire)
    {
        check(tree_n.contains(slot), "slots retired while N was in flight are retired by N+1");
    }
    for (auto slot : slots_of(next))
    {
        check(!tree_n.contains(slot), "N+1 never overwrites a page of the durable tree N");
    }
    r.write_pages(next);
    index.scrub();
    r.commit(next);
    index.scrub();
    r.reopen();
    check(
        r.index->get(0) == index_value(6) && r.index->get(64) == index_value(5) && r.index->get(128) == index_value(3),
        "the tree of N+1 reopens"
    );
}

void deferred_extent_choice()
{
    deferred_rig r({raid_layout::mirror, 2}, 320ULL * 64, 512, 400);
    auto update = [&](unsigned count, unsigned step, unsigned value)
    {
        std::vector<paged_index::index_change> changes;
        changes.reserve(count);
        for (unsigned i = 0; i < count; ++i)
        {
            changes.push_back({64ULL * i * step, index_value(value)});
        }
        r.index->apply_deferred(changes);
    };
    update(320, 1, 1);
    r.checkpoint();
    update(96, 2, 2);
    r.checkpoint();
    r.reopen(); // cursor starts before 96 isolated holes and a contiguous tail
    update(40, 6, 3);
    check(!r.index->checkpoint_due(16), "skip fragmented holes when a contiguous COW extent fits");
    auto captured = r.capture();
    auto slots = slots_of(captured);
    check(slots.size() == 45 && slots.back() - slots.front() == 44, "one extent for 40 leaves and five parents");
    r.write_pages(captured);
    r.commit(captured);
    r.reopen();
    for (unsigned i = 0; i < 320; ++i)
    {
        const auto value = i < 240 && !(i % 6) ? 3 : i < 192 && !(i % 2) ? 2 : 1;
        check(r.index->get(i * 64ULL) == index_value(value), "extent selection preserves live pages");
    }
    r.index->scrub();
}

void deferred_dirty_limit()
{
    {
        deferred_rig r({raid_layout::mirror, 2}, 4096, 32, 4);
        auto& index = *r.index;
        refuses(
            errc::bounds,
            [&]
            { apply(index, {{0, index_value(1)}, {64, index_value(1)}, {128, index_value(1)}, {192, index_value(1)}}); }
        );
        apply(index, {{0, index_value(1)}, {64, index_value(2)}, {128, index_value(3)}});
        check(index.dirty_pages() == 4 && index.checkpoint_due(), "the overlay reached its limit");
        refuses(errc::no_space, [&] { apply(index, {{192, index_value(4)}}); });
        apply(index, {{0, index_value(7)}});
        check(
            index.dirty_pages() == 4 && index.get(192) == std::nullopt && index.get(0) == index_value(7)
                && index.stats().entries == 3,
            "the limit admits changes to dirty nodes only"
        );
        // J7: while a capture is in flight, only the nodes changed since it count against the limit.
        auto captured = r.capture();
        apply(index, {{192, index_value(4)}});
        apply(index, {{256, index_value(5)}, {0, index_value(8)}});
        check(index.dirty_pages() == 6, "foreground changes are admitted during a checkpoint");
        refuses(errc::no_space, [&] { apply(index, {{320, index_value(6)}}); });
        check(index.dirty_pages() == 6 && index.stats().entries == 5, "a refused batch changes nothing");
        r.write_pages(captured);
        r.commit(captured);
        check(index.dirty_pages() == 4 && index.get(0) == index_value(8), "the fresh nodes stay dirty");
        r.checkpoint();
        apply(index, {{320, index_value(6)}});
        check(index.dirty_pages() == 2 && !index.checkpoint_due(), "a checkpoint frees the overlay");
        r.checkpoint();
        r.reopen();
        check(r.index->stats().entries == 6 && r.index->get(256) == index_value(5), "the limit run reopens");
    }
    {
        // Eight pages, two levels: two pages are the COW reserve and the overlay needs free slots.
        deferred_rig r({raid_layout::raid5, 3}, 4096, 8, 8);
        auto& index = *r.index;
        for (std::uint64_t leaf = 0; leaf < 5; ++leaf)
        {
            apply(index, {{leaf * 64, index_value(leaf)}});
        }
        refuses(errc::no_space, [&] { apply(index, {{std::uint64_t{5} * 64, index_value(5)}}); });
        r.checkpoint();
        refuses(
            errc::no_space,
            [&] { apply(index, {{0, std::nullopt}, {64, index_value(9)}, {128, index_value(9)}}); }
        );
        apply(index, {{64, index_value(9)}});
        r.checkpoint();
        apply(index, {{0, std::nullopt}, {128, std::nullopt}});
        r.checkpoint();
        index.scrub();
        check(
            index.stats().used_pages == 4 && index.get(64) == index_value(9) && index.get(0) == std::nullopt,
            "a nearly full arena still checkpoints, and removals free pages"
        );
    }
}

// J7 at recovery: the journal can hold the dirty limit plus the capture that was in flight. Replay
// rebuilds all of it, on a read-only and on a writable assembly, although it exceeds the limit that
// requests are admitted against (S1-7e: the source decides, not the store's writability).
void deferred_replay_beyond_limit()
{
    for (bool writable : {false, true})
    {
        deferred_rig r({raid_layout::raid5, 3}, 4096, 32, 8);
        std::vector<std::uint64_t> journal;
        for (std::uint64_t leaf = 0; leaf < 7; ++leaf)
        {
            journal.push_back(leaf * 64);
            apply(*r.index, {{leaf * 64, index_value(leaf)}});
        }
        auto captured = r.capture();
        r.write_pages(captured);
        for (std::uint64_t leaf = 7; leaf < 14; ++leaf)
        {
            journal.push_back(leaf * 64);
            apply(*r.index, {{leaf * 64, index_value(leaf)}});
        }
        check(r.index->dirty_pages() == 15, "the limit plus the capture in flight are dirty");
        r.reopen(writable); // power cut before the certificate
        if (writable)
        {
            bool refused = false;
            for (auto key : journal)
            {
                try
                {
                    apply(*r.index, {{key, index_value(key / 64)}});
                }
                catch (const error& e)
                {
                    refused = e.code == errc::no_space;
                    break;
                }
            }
            check(refused, "requests are admitted against the dirty limit");
            r.reopen(true);
        }
        for (auto key : journal)
        {
            replay(*r.index, {{key, index_value(key / 64)}});
        }
        for (auto key : journal)
        {
            check(r.index->get(key) == index_value(key / 64), "the whole journal replays");
        }
        check(r.index->dirty_pages() == 15, "replay rebuilds the overlay beyond the limit");
    }
}

// F5 (index part): random batches against a std::map oracle across captures, changes in flight,
// abandoned checkpoints and power cuts (every policy) before and after the certificate. The durable
// slot set is modelled from each capture's pages and retire list: a capture never writes a slot of the
// durable tree and only retires its slots, and the durable tree is scrubbed on every member regularly.
struct oracle_counts
{
    std::size_t batches = 0, changes = 0;
};

oracle_counts deferred_oracle_run(raid_config config, std::size_t batches, std::uint64_t seed)
{
    constexpr std::uint64_t key_limit = 1ULL << 18; // three levels
    constexpr std::uint64_t hot_leaves = 96;
    deferred_rig r(config, key_limit, 512, 48);
    std::mt19937_64 rng(seed);
    payload_map live;
    payload_map durable;
    std::set<std::uint32_t> durable_slots;
    oracle_counts counts;
    std::size_t refused = 0;
    std::size_t captures = 0;
    std::size_t cuts = 0;
    auto pick = [&]
    {
        auto leaf = rng() % hot_leaves;
        return (leaf * 2741 * 64 + rng() % 64) % key_limit;
    };
    auto check_key = [&](std::uint64_t key)
    {
        auto it = live.find(key);
        auto expected = it == live.end() ? std::optional<paged_index::index_payload>{} : it->second;
        check(r.index->get(key) == expected, "deferred lookup equals the oracle");
    };
    auto check_all = [&]
    {
        for (const auto& [key, value] : live)
        {
            check(r.index->get(key) == value, "deferred index equals the oracle");
        }
        check(r.index->stats().entries == live.size(), "deferred entry count equals the oracle");
    };
    // One batch; false when the overlay refused it (and nothing changed).
    auto batch = [&]
    {
        std::vector<paged_index::index_change> changes;
        std::set<std::uint64_t> keys;
        for (auto count = 1 + rng() % 8; count > 0; --count)
        {
            auto key = pick();
            if (!keys.insert(key).second)
            {
                continue;
            }
            if (rng() % 3)
            {
                changes.push_back({key, index_value(rng())});
            }
            else
            {
                changes.push_back({key, std::nullopt});
            }
        }
        const auto dirty = r.index->dirty_pages();
        try
        {
            r.index->apply_deferred(changes);
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "only a full overlay refuses a small batch");
            check(
                r.index->dirty_pages() == dirty && r.index->stats().entries == live.size(),
                "a refused batch changes nothing"
            );
            ++refused;
            for (auto key : keys)
            {
                check_key(key);
            }
            return false;
        }
        for (const auto& c : changes)
        {
            if (c.value)
            {
                live[c.key] = *c.value;
            }
            else
            {
                live.erase(c.key);
            }
        }
        ++counts.batches;
        counts.changes += changes.size();
        for (auto key : keys)
        {
            check_key(key);
        }
        check_key(pick());
        return true;
    };
    auto make_durable = [&](const paged_index::index_capture& captured, payload_map& snapshot)
    {
        for (auto slot : captured.retire)
        {
            check(durable_slots.erase(slot) == 1, "a capture retires only slots of the durable tree");
        }
        for (auto slot : slots_of(captured))
        {
            durable_slots.insert(slot);
        }
        durable = std::move(snapshot);
    };
    auto reopen = [&]
    {
        r.reopen(true, static_cast<power_cut_policy>(rng() % 4), rng());
        live = durable;
        ++cuts;
        check_all();
        check(r.index->stats().used_pages == durable_slots.size(), "the durable slot model holds");
    };
    auto checkpoint = [&]
    {
        auto captured = r.capture();
        auto snapshot = live;
        ++captures;
        for (auto slot : slots_of(captured))
        {
            check(!durable_slots.contains(slot), "a capture never overwrites a page of the durable tree");
        }
        r.write_pages(captured);
        if (captures % 32 == 0)
        {
            r.index->scrub();
        }
        for (auto in_flight = rng() % 4; in_flight > 0; --in_flight)
        {
            (void)batch();
        }
        switch (rng() % 10)
        {
            case 0: // power cut before the certificate
                reopen();
                break;
            case 1: // power cut after the certificate
                r.store->commit(captured.root);
                make_durable(captured, snapshot);
                reopen();
                break;
            case 2: // the checkpoint failed before its certificate
                r.index->abandon_capture(captured.id);
                break;
            default:
                r.commit(captured);
                make_durable(captured, snapshot);
                check(r.index->stats().used_pages == durable_slots.size(), "the durable slot model holds");
                if (captures % 16 == 0)
                {
                    check_all();
                }
        }
    };
    while (counts.batches < batches)
    {
        if (!batch())
        {
            checkpoint();
            continue;
        }
        if (r.index->checkpoint_due() || rng() % 64 == 0)
        {
            checkpoint();
        }
    }
    checkpoint();
    r.checkpoint();
    check_all();
    r.index->scrub();
    r.reopen();
    check_all();
    r.index->scrub();
    std::cout << "  " << counts.batches << " deferred batches (" << counts.changes << " changes), " << captures
              << " captures, " << cuts << " cuts, " << refused << " refused batches\n";
    return counts;
}

// golden-begin: also compiled against older sources to check that immediate media did not change.
std::uint64_t immediate_media_digest()
{
    std::uint64_t digest = 1469598103934665603ULL;
    auto mix = [&](std::uint8_t byte) { digest = (digest ^ byte) * 1099511628211ULL; };
    auto value = [](std::uint64_t n)
    {
        paged_index::index_payload v{};
        for (unsigned i = 0; i < 8; ++i)
        {
            v[i] = static_cast<std::uint8_t>(n >> (8 * i));
        }
        return v;
    };
    for (unsigned layout = 0; layout < 2; ++layout)
    {
        const raid_config config = layout ? raid_config{raid_layout::raid5, 4} : raid_config{raid_layout::mirror, 2};
        constexpr std::uint32_t pages = 256;
        auto scheduler = std::make_shared<simulation_scheduler>();
        std::vector<std::shared_ptr<media_image>> media;
        std::vector<std::shared_ptr<storage_device>> devices;
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            media.push_back(
                std::make_shared<media_image>(
                    "golden-" + std::to_string(i),
                    checkpoint_store::media_size + std::size_t{pages} * paged_index::page_size
                )
            );
            devices.push_back(std::make_shared<memory_device>(media.back(), scheduler));
        }
        std::mt19937_64 rng(11 + layout);
        auto run = [&](paged_index& index)
        {
            for (unsigned round = 0; round < 600; ++round)
            {
                std::vector<paged_index::index_change> batch;
                std::set<std::uint64_t> keys;
                for (auto count = 1 + rng() % 12; count > 0; --count)
                {
                    auto key = (rng() % 32) * 4099 % (1ULL << 20);
                    if (keys.insert(key).second)
                    {
                        batch.push_back({key, rng() % 4 ? std::optional(value(rng())) : std::nullopt});
                    }
                }
                std::optional<byte_buffer> context;
                if (rng() % 5 == 0 && layout)
                {
                    context = byte_buffer(rng() % 64, static_cast<std::uint8_t>(round));
                }
                index.apply(batch, context);
            }
            index.scrub();
        };
        if (!layout)
        {
            paged_index index(checkpoint_store::create(devices, config, "golden"), 1ULL << 20, pages, 4);
            run(index);
        }
        else
        {
            auto store = checkpoint_store::create(devices, config, "golden");
            paged_index index(
                store,
                paged_index::page_arena{std::uint64_t{pages / 2} * paged_index::page_size, 1ULL << 20, pages / 2, 8},
                [&](const byte_buffer& root) { store.commit(root); }
            );
            run(index);
        }
        for (const auto& m : media)
        {
            for (auto byte : m->bytes)
            {
                mix(byte);
            }
        }
    }
    return digest;
}

// golden-end
} // namespace

void paged_index_deferred_tests()
{
    paired_lookup();
    dense_checksum_recovery();
    deferred_api_rules();
    deferred_capture_endings();
    deferred_slot_retirement();
    deferred_extent_choice();
    deferred_dirty_limit();
    deferred_replay_beyond_limit();
}

void paged_index_deferred_oracle()
{
    auto main = deferred_oracle_run({raid_layout::raid5, 3}, 100000, 1);
    auto mirror = deferred_oracle_run({raid_layout::mirror, 2}, 5000, 2);
    auto raid6 = deferred_oracle_run({raid_layout::raid6, 4}, 5000, 3);
    check(
        main.batches >= 100000 && mirror.batches + raid6.batches >= 10000,
        "the F5 oracle ran 10^5 batches on RAID5 and more on mirror and RAID6"
    );
}

// Immediate publication writes exactly the media of the release before deferred publication (S1-5).
// The digest holds only if nothing else calls getrandom (random_uuid) while it runs: the suite runs
// cases one at a time, and no earlier case may leave a thread that creates UUIDs behind.
void paged_index_immediate_golden()
{
    fixed_random = true;
    random_state = 0;
    std::uint64_t digest = 0;
    try
    {
        digest = immediate_media_digest();
    }
    catch (...)
    {
        fixed_random = false;
        throw;
    }
    fixed_random = false;
    std::cout << "  immediate media digest " << std::hex << digest << std::dec << '\n';
    check(digest == 0xc08222b6351f68ebULL, "immediate-mode media are byte-identical to the S1-5 release");
}
} // namespace tau::shora::test
