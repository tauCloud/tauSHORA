#include <tau/shora/fs/dirty_set.hpp>
#include "../support/cases.hpp"
#include "../support/harness.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <tuple>

namespace tau::shora::test
{
namespace
{
using key = dirty_set::key;
using page = dirty_set::page;
constexpr auto unit = dirty_set::page_size;
constexpr key a{2, 0};
constexpr key b{2, unit};
constexpr key c{3, 0};

void versions()
{
    dirty_set set(1);
    rejects([&] { set.write(a, 0, 0); });
    rejects([&] { set.write({2, 1}, 1, 0); });
    auto slot = set.write(a, 1, 0);
    check(slot && set.slot_for(a) == slot, "live heat slot");
    check(!set.select({1, 999}).through && set.select({1, 1000}).write.size() == 1, "cold batch deadline");
    check(set.write(a, 2, 10000, {}, slot) == slot, "overwrite keeps the slot");
    rejects([&] { set.write(a, 2, 10001); });
    rejects([&] { set.write(b, 3, 10001); });
    check(!set.erase(a, 1) && !set.carry(a, 1, 3), "late completion cannot replace a newer write");
    check(set.carry(a, 2, 3), "carry latest storage version");
    check(set.find(a, 59999) == page{a, 3, 2, 0, 10000, 1, true}, "copy preserves age and user LSN");
    check(!set.select({3, 69999}).through && set.select({3, 70000}).write.size() == 1, "hot idle deadline");
    check(!set.find(a, UINT64_MAX)->rewrites, "long idle decays without a wide shift");
    check(set.erase(a, 3) && !set.find(a, 0), "remove current version");
    check(!set.slot_for(a) && set.write(b, 4, 2000000, 0, slot) == slot, "reuse a retired slot");
    rejects([&] { set.write(a, 5, 2000001, {}, slot); });
    set.write(b, 5, 2000001);
    check(set.select({5, 2000001}).write.size() == 1, "replayed first dirty time caps hot life");
    set.erase(b, 5);
    set.write(c, 6, 0);
    set.write(c, 7, 10001);
    check(!set.find(c, 10001)->hot, "outside promotion window");

    dirty_set repeated(1);
    for (unsigned i = 1; i <= 10000; ++i)
    {
        repeated.write(a, i, i);
        check(!repeated.select({i, i}).through, "one hot page stays in the log");
    }
    auto drain = repeated.select({.through = 10000, .now_ms = 10000, .drain = true});
    check(drain.write == std::vector<page>{{a, 10000, 10000, 1, 10000, 9999, true}}, "one final image");
    check(repeated.find(a, 70000)->rewrites == 4999, "decay after one half-life");
}

void hot_deadlines()
{
    dirty_set::policy options;
    options.hot_batch_ms = 1000;
    dirty_set set(128, options);
    std::mt19937 random(4753); // NOLINT(bugprone-random-generator-seed) Repeat the same hot cohort.
    std::uint64_t lsn = 0;
    for (unsigned i = 0; i < 128; ++i)
    {
        set.write({2, i * unit}, ++lsn, i);
    }
    for (unsigned pass = 1; pass <= 200; ++pass)
    {
        for (unsigned i = 0; i < 128; ++i)
        {
            const key id{2, i * unit};
            const auto now = pass * 8900ULL + random() % 500;
            set.write(id, ++lsn, now);
            if (random() % 8 == 0)
            {
                const auto source = lsn;
                check(set.carry(id, source, ++lsn), "failed hot copy");
            }
        }
        check(set.hot_pages() == 128 && !set.select({lsn, pass * 8900ULL + 500}).through, "early hot batch");
    }
    const auto turn = set.select({lsn, options.max_age_ms});
    check(turn.write.size() == 128 && turn.carry.empty(), "missed absolute hot cohort");
    for (const auto& item : turn.write)
    {
        check(item.first_ms == item.id.offset / unit, "rewrite reset the absolute deadline");
    }
}

void wide_selection()
{
    dirty_set set(8, {.stripe_pages = 2});
    set.pin(a, unit);
    for (unsigned i = 0; i < 5; ++i)
    {
        const key id{2, i * unit};
        set.write(id, 2 * i + 1, 0);
        set.write(id, 2 * i + 2, 1);
    }
    set.write(b, 11, 2);
    check(set.counts(2, unit, 4 * unit).first == 3 && !set.counts(2, 5 * unit).first, "wrong overwrite range");
    const auto ready = set.select({.through = 11, .now_ms = 2, .wide = true});
    check(ready.write.size() == 3 && ready.carry.size() == 2, "short stripe of second touches");
    check(ready.carry[0].id == a && ready.carry[1].id == b, "lost a pin or an active page");
    const auto forced = set.select({.through = 11, .now_ms = 2, .drain = true, .wide = true});
    check(forced.write.size() == 4 && forced.carry.size() == 1 && forced.carry[0].id == a, "wide drain lost pin");
}

void replay_order()
{
    dirty_set online(128);
    dirty_set replay(128);
    replay.begin_replay();
    for (auto* set : {&online, &replay})
    {
        set->restore({a, 3, 1, 10, 15, 3, true});
        for (unsigned i = 0; i < 256; ++i)
        {
            set->write({3, (i * 43 % 113) * unit}, 4 + i, 19 + i);
        }
        check(set->erase(c, 230) && set->carry(a, 3, 260), "replay ordered erase and copy");
        set->write(b, 261, 280);
    }
    check(replay.size() == online.size() && replay.find(a, 280) == online.find(a, 280), "replay versions");
    replay.finish_replay();
    check(replay.counts(3) == online.counts(3) && replay.hot_pages() == online.hot_pages(), "replay summaries");
    for (auto* set : {&online, &replay})
    {
        set->pin(b);
        set->write(c, 262, 281);
    }
    const dirty_set::request turn{.through = 262, .now_ms = 500, .drain = true};
    const auto expected = online.select(turn);
    const auto actual = replay.select(turn);
    check(actual.write == expected.write && actual.carry == expected.carry, "replay placement");
}

void ranges()
{
    dirty_set set(4, {.pin_intervals = 2, .pinned_pages = 2});
    rejects([&] { set.pin(a, 0); });
    rejects([&] { set.pin({2, INT64_MAX}); });
    rejects([&] { set.pin({2, INT64_MAX - 1}, 2); });
    set.pin({2, 2 * unit + 1}, 1);
    set.pin(a, 1);
    set.pin({2, unit - 1}, 2);
    set.pin(b, unit);
    check(set.pins().size() == 1 && set.pins().front() == dirty_set::interval{2, 0, 3 * unit}, "rounded union");
    set.pin(c);
    rejects([&] { set.unpin(b, 1); });
    check(set.pinned(b) && set.pinned({3, 400 * unit}), "failed split changes nothing");
    set.unpin(c);
    set.unpin(b, 1);
    set.unpin(b, unit);
    check(set.pins().size() == 2 && !set.pinned(b) && set.pinned(a), "subtract by whole pages");
    set.write(a, 1, 0);
    set.write(b, 1, 0);
    set.write({2, 2 * unit}, 1, 0);
    rejects([&] { set.pin(a); });
    check(!set.pinned(b) && set.pinned_pages() == 2, "refused quota on union");
    set.unpin(a);
    set.pin(a, 2 * unit);
    set.pin(c);
    rejects([&] { set.write(c, 2, 0); });
    set.write(a, 2, 5);
    check(set.size() == 3 && set.pinned_pages() == 2, "charge one live version only");
    set.erase(b, 1);
    set.write(c, 3, 5);
    auto pack = set.select({.through = 3, .now_ms = 10000000, .ring_percent = 100, .drain = true});
    check(
        pack.write.size() == 1 && pack.write[0].id.offset == 2 * unit && pack.carry.size() == 2,
        "pins survive drain"
    );
}

void placement()
{
    dirty_set set(10, {.stripe_pages = 4, .ticket_pages = 6});
    set.write(c, 1, 0);
    set.write(c, 2, 5);
    set.write(a, 3, 10);
    set.pin(a, unit);
    check(!set.select({3, 2000}).through, "no work for a pin and a hot page");
    set.write(b, 4, 10);
    auto oldest = set.select({3, 1010});
    check(oldest.through == 3 && oldest.write.empty() && oldest.carry.size() == 2, "sweep before overdue suffix");
    check(oldest.carry[0].lsn == 2 && oldest.carry[1].lsn == 3, "one current copy per key");
    check(set.carry(c, 2, 5) && set.carry(a, 3, 6), "move live prefix");
    check(set.select({3, 1010}).carry.empty() && set.select({4, 1010}).write[0].id == b, "retry skips copies");
    check(!set.select({6, 20, 69}).through, "below pressure");
    auto start = set.select({6, 20, 0, 70});
    check(start.cleaning && start.write.size() == 1 && start.write.front().id == b, "reservation pressure");
    check(set.select({6, 20, 51}).cleaning && !set.select({6, 20, 50}).through, "low watermark");
    auto hard = set.select({6, 20, 85});
    check(hard.write.size() == 2 && hard.write.back().id == c && hard.carry[0].id == a, "critical keeps only pins");
    auto uncertain = set.select({.through = 6, .now_ms = 0, .clock_uncertain = true});
    check(uncertain.write == hard.write, "clock uncertainty overrides retention");

    dirty_set files(8, {.stripe_pages = 4, .ticket_pages = 6});
    for (unsigned i = 0; i < 8; ++i)
    {
        files.write({20 - i, 0}, i + 1, i);
        auto plan = files.select({i + 1, i});
        check(plan.write.size() == (i < 3 ? 0 : 4), "whole stripes up to ticket");
    }
    auto tail = files.select({8, 9, 0, 0, 2});
    check(tail.write.size() == 6 && tail.carry.size() == 2, "finish tail before full stripe");
    check(tail.write.front().id.ino == 15 && tail.write.back().id.ino == 20, "oldest admitted in inode order");
    rejects([&] { files.select({8, 9, 0, 0, 4}); });
    dirty_set small(2, {.prefix_pages = 1});
    small.write(a, 1, 0);
    small.write(b, 1, 0);
    rejects([&] { small.select({1, 0, 90}); });
    check(!small.select({1, 0, 60}).cleaning && small.size() == 2, "no partial plan on overflow");
}

void sweeps()
{
    dirty_set set(4, {.stripe_pages = 2, .ticket_pages = 2});
    set.pin(a, unit);
    set.write(a, 1, 0);
    set.write(b, 2, 0);
    set.write(b, 3, 1);
    std::uint64_t head = 3;
    for (unsigned lap = 0; lap < 100; ++lap)
    {
        set.write(c, ++head, 2 + lap);
        set.write({3, unit}, ++head, 2 + lap);
        auto target = head;
        auto plan = set.select({target, 2 + lap, 80});
        check(plan.write.size() == 2 && plan.carry.size() == 2, "cold stripe past hot and pinned pages");
        for (auto p : plan.carry)
        {
            check(set.carry(p.id, p.lsn, ++head), "copy survives sweep");
        }
        for (auto p : plan.write)
        {
            check(p.id.ino == 3 && set.erase(p.id, p.lsn), "only unpinned cold data placed");
        }
        auto retry = set.select({.through = target, .now_ms = 2 + lap, .sweep = true});
        check(retry.through == target && retry.carry.empty() && retry.write.empty(), "retry never recopies");
    }
    check(set.find(a, 102)->user_lsn == 1 && set.find(b, 102)->last_ms == 1, "copies preserve user state");
    set.unpin(a);
    auto final = set.select({.through = head, .now_ms = 102, .drain = true});
    check(final.write.size() == 2 && final.write.front().id == a, "unpin and drain");

    dirty_set warm(2, {.promote_ms = 10, .decay_ms = 10, .promote_rewrites = 2});
    warm.write(a, 1, 0);
    warm.write(a, 2, 1);
    warm.write(a, 3, 11);
    check(!warm.find(a, 11)->hot, "decay before promotion");
    warm.write(a, 4, 12);
    check(warm.find(a, 12)->hot, "configured rewrite threshold");
    warm.write(a, 5, 19);
    warm.write(a, 6, 21);
    check(warm.find(a, 21)->rewrites == 2, "continuous rewrites also decay");
    warm.write(a, 7, 50);
    check(warm.find(a, 50)->hot && !warm.find(a, 50)->rewrites, "decay alone does not end retention");
    rejects([] { dirty_set invalid(1, {.decay_ms = 0}); });
    rejects([] { dirty_set invalid(1, {.low_percent = 70}); });
}

// A scan of independent page and pin maps. No LSN list, subtree counts,
// deadline cache or interval operations are shared with the implementation.
struct model
{
    std::map<key, page> pages;
    std::set<key> pins;
    bool cleaning = false;

    static page at(page p, std::uint64_t now)
    {
        for (auto tick = p.last_ms + 1; tick <= now && p.rewrites; ++tick)
        {
            if ((tick - p.first_ms) % 17 == 0)
            {
                p.rewrites /= 2;
            }
        }
        return p;
    }

    void write(key id, std::uint64_t lsn, std::uint64_t now)
    {
        page value{id, lsn, lsn, now, now};
        if (pages.contains(id))
        {
            auto old = at(pages.at(id), now);
            value.first_ms = old.first_ms;
            value.rewrites = old.rewrites + (now - old.last_ms <= 11);
            value.hot = value.rewrites >= 1 || (old.hot && now - old.last_ms < 71);
        }
        pages[id] = value;
    }

    void compare(dirty_set& set, dirty_set::request turn)
    {
        auto pressure = std::max(turn.ring_percent, turn.reserved_percent);
        if (pressure <= 40 || pressure >= 65)
        {
            cleaning = pressure >= 65;
        }
        bool force = turn.drain || turn.clock_uncertain || pressure >= 90;
        bool run = turn.sweep || cleaning;
        bool partial = cleaning || force;
        std::size_t cold = 0;
        std::size_t pinned = 0;
        std::vector<page> eligible;
        std::map<key, page> carry;
        for (auto [id, record] : pages)
        {
            auto p = at(record, turn.now_ms);
            check(set.find(id, turn.now_ms) == p, "model page state");
            bool covered = pins.contains(id);
            pinned += covered;
            bool due = p.hot ? turn.now_ms - p.last_ms >= 71 || turn.now_ms - p.first_ms >= 139
                             : turn.now_ms - p.first_ms >= 23;
            if (!covered)
            {
                cold += !p.hot;
                run |= force || due || cold >= 6;
            }
            if (p.lsn <= turn.through)
            {
                carry[id] = p;
                if (!covered && (!p.hot || force || due))
                {
                    eligible.push_back(p);
                    partial |= due;
                }
            }
        }
        check(set.size() == pages.size() && set.pinned_pages() == pinned, "model page counts");
        auto plan = set.select(turn);
        check(plan.cleaning == cleaning && plan.through == (run ? turn.through : 0), "model trigger");
        if (!run)
        {
            check(plan.write.empty() && plan.carry.empty(), "idle turn");
            return;
        }
        std::sort(
            eligible.begin(),
            eligible.end(),
            [](auto x, auto y)
            { return std::tie(x.hot, x.first_ms, x.lsn, x.id) < std::tie(y.hot, y.first_ms, y.lsn, y.id); }
        );
        std::size_t count = 0;
        for (std::size_t i = 1; i <= eligible.size() && i <= 7; ++i)
        {
            if ((i + turn.tail_pages) % 4 == 0 || (partial && i + turn.tail_pages < 4))
            {
                count = i;
            }
        }
        eligible.resize(count);
        std::sort(
            eligible.begin(),
            eligible.end(),
            [](auto x, auto y) { return std::tie(x.hot, x.id) < std::tie(y.hot, y.id); }
        );
        check(plan.write == eligible, "model placement");
        for (auto p : eligible)
        {
            carry.erase(p.id);
        }
        for (auto p : plan.carry)
        {
            check(carry.contains(p.id) && carry.at(p.id) == p, "model carried version");
            carry.erase(p.id);
        }
        check(carry.empty(), "model complete prefix");
    }
};

void randomized()
{
    dirty_set set(
        64,
        {.batch_ms = 23,
         .promote_ms = 11,
         .decay_ms = 17,
         .idle_ms = 71,
         .max_age_ms = 139,
         .low_percent = 40,
         .high_percent = 65,
         .critical_percent = 90,
         .batch_pages = 6,
         .stripe_pages = 4,
         .ticket_pages = 7}
    );
    model ref;
    std::mt19937 random(47); // NOLINT(bugprone-random-generator-seed) Reproduce failures.
    std::uint64_t now = 0;
    for (std::uint64_t lsn = 1; lsn <= 10000; ++lsn)
    {
        now += random() % 3;
        key id{2 + random() % 4, random() % 16 * unit};
        auto op = random() % 10;
        if (op < 5)
        {
            set.write(id, lsn, now);
            ref.write(id, lsn, now);
        }
        else if (op < 7)
        {
            auto count = 1 + random() % 5;
            auto start = key{id.ino, id.offset + 1};
            if (op == 5)
            {
                set.pin(start, count * unit - 2);
            }
            else
            {
                set.unpin(start, count * unit - 2);
            }
            for (unsigned i = 0; i < count; ++i)
            {
                key target{id.ino, id.offset + i * unit};
                if (op == 5)
                {
                    ref.pins.insert(target);
                }
                else
                {
                    ref.pins.erase(target);
                }
            }
            std::vector<dirty_set::interval> canonical;
            for (auto k : ref.pins)
            {
                if (!canonical.empty() && canonical.back().ino == k.ino && canonical.back().end == k.offset)
                {
                    canonical.back().end += unit;
                }
                else
                {
                    canonical.push_back({k.ino, k.offset, k.offset + unit});
                }
            }
            check(std::ranges::equal(set.pins(), canonical), "canonical pins match page bitmap");
        }
        else if (ref.pages.contains(id))
        {
            if (op == 7)
            {
                check(set.carry(id, ref.pages.at(id).lsn, lsn), "model copy");
                ref.pages.at(id).lsn = lsn;
            }
            else
            {
                check(set.erase(id, ref.pages.at(id).lsn), "model erase");
                ref.pages.erase(id);
            }
        }
        dirty_set::request turn{lsn - random() % std::min<std::uint64_t>(lsn, 100), now};
        turn.ring_percent = random() % 101;
        turn.reserved_percent = random() % 80;
        turn.tail_pages = random() % 4;
        turn.sweep = random() % 8 == 0;
        turn.drain = random() % 8 == 0;
        ref.compare(set, turn);
    }
}
} // namespace

void shorafs_dirty_set_tests()
{
    versions();
    hot_deadlines();
    wide_selection();
    replay_order();
    ranges();
    placement();
    sweeps();
    randomized();
}
} // namespace tau::shora::test
