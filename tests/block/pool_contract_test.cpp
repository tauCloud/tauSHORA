#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
struct member_work
{
    std::size_t data_flushes = 0, metadata_flushes = 0, metadata_fua = 0;
    bool operator==(const member_work&) const = default;
};

// Counts the member commands of every group of a pool rig from the next open on.
struct pool_counters
{
    std::shared_ptr<native_io_counts> data = std::make_shared<native_io_counts>();
    std::shared_ptr<metadata_counts> metadata = std::make_shared<metadata_counts>();

    void attach(pool_rig& rig) const
    {
        for (auto& g : rig.groups)
        {
            for (auto& device : g.zd)
            {
                device = std::make_shared<counted_zoned_device>(device, data);
            }
            for (auto& device : g.md)
            {
                device = std::make_shared<counted_metadata>(device, metadata);
            }
        }
    }

    void reset() const
    {
        data->data_flushes = 0;
        *metadata = {};
    }

    member_work take() const
    {
        member_work w{data->data_flushes, metadata->flushes, metadata->fua};
        reset();
        return w;
    }
};

// RAID5x3 4Kn with a 4 KiB stripe unit: a translated record (header and payload) seals one stripe, a
// zoned 4 KiB append stays in the RAM tail. A commit flushes the three written data members, then
// writes the journal group with FUA to the two replicas.
void expect(const char* what, const member_work& write, const member_work& flush, member_work w, member_work f)
{
    std::cout << "  " << what << ": write " << write.data_flushes << " data flushes, " << write.metadata_flushes
              << " metadata flushes, " << write.metadata_fua << " FUA; FLUSH " << flush.data_flushes
              << " data flushes, " << flush.metadata_flushes << " metadata flushes, " << flush.metadata_fua << " FUA\n";
    check(write == w && flush == f, what);
}
} // namespace

// Member work of a 4 KiB pool or block write, then of a FLUSH (RFC 0023 S1-8b).
void pool_block_write_counts()
{
    const raid_config raid5{raid_layout::raid5, 3};
    {
        pool_rig rig({raid5, raid5}, 48, 4096);
        pool_counters counts;
        counts.attach(rig);
        std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "counts");
        // Allocation prefers the group with the fewest zones: "a" lands in group 0, "b" and "z" in 1.
        pool->create_volume("a", 5);
        pool->add_group(rig.create(1));
        pool->create_volume("b", 4);
        pool->create_volume("z", 1);
        for (const auto& [name, v] : pool->volumes())
        {
            for (const auto& x : v.extents)
            {
                check(x.group == (name == "a" ? 0U : 1U), "count fixture places its volumes");
            }
        }
        block_volume cross(pool, "b", 4);
        block_volume anchored(pool, "a", 4);
        pool->flush();
        for (bool translated : {false, true})
        {
            for (bool anchor : {false, true})
            {
                if (!translated && anchor)
                {
                    continue;
                }
                auto& block = anchor ? anchored : cross;
                auto write = [&](std::uint8_t value)
                {
                    if (translated)
                    {
                        block.write(1, byte_buffer(4096, value));
                    }
                    else
                    {
                        pool->append("z", 0, byte_buffer(4096, value));
                    }
                };
                write(1);
                write(1);
                pool->flush();
                counts.reset();
                write(2);
                auto written = counts.take();
                pool->flush();
                auto flushed = counts.take();
                // D8 commits every write (the cross-group map with a second transaction) and leaves the
                // FLUSH nothing. Otherwise only a cross-group translated write commits, its data with FUA.
                const member_work commit{translated ? 3U : 0U, 0, 2};
                const member_work none{};
                if (!translated)
                {
                    expect(
                        "pool zoned append in group 1: 0 commits, FLUSH 1",
                        written,
                        flushed,
                        per_request_durability ? commit : none,
                        per_request_durability ? none : commit
                    );
                }
                else if (anchor)
                {
                    expect(
                        "pool block write, anchor group: 0 commits, FLUSH 1",
                        written,
                        flushed,
                        per_request_durability ? commit : none,
                        per_request_durability ? none : commit
                    );
                }
                else
                {
                    expect(
                        "pool block write, data group 1: a FUA data commit, FLUSH commits the map",
                        written,
                        flushed,
                        per_request_durability ? member_work{3, 0, 4} : commit,
                        per_request_durability ? none : member_work{0, 0, 2}
                    );
                }
            }
        }
    }
    {
        native_rig rig(raid5, 4096, 6);
        auto io = std::make_shared<native_io_counts>();
        auto meta = std::make_shared<metadata_counts>();
        for (auto& device : rig.devices)
        {
            device = std::make_shared<counted_zoned_device>(device, io);
        }
        for (auto& device : rig.metadata.devices)
        {
            device = std::make_shared<counted_metadata>(device, meta);
        }
        auto array = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 5, 4096);
        array->create_volume("block", 5);
        block_volume block(array, "block", 16);
        block.write(1, byte_buffer(4096, 1));
        block.write(1, byte_buffer(4096, 1));
        block.flush();
        io->data_flushes = 0;
        *meta = {};
        block.write(1, byte_buffer(4096, 2));
        member_work written{io->data_flushes, meta->flushes, meta->fua};
        io->data_flushes = 0;
        *meta = {};
        block.flush();
        member_work flushed{io->data_flushes, meta->flushes, meta->fua};
        const member_work commit{3, 0, 2};
        expect(
            "array block write: 0 commits, FLUSH 1",
            written,
            flushed,
            per_request_durability ? commit : member_work{},
            per_request_durability ? member_work{} : commit
        );
    }
}

namespace
{
// The 2.3 oracle for one translated volume: each block may hold its value at the last completed FLUSH,
// or the value of any write started after it, completed or in flight.
struct block_oracle
{
    std::vector<std::uint8_t> latest;
    std::vector<std::set<std::uint8_t>> allowed;

    explicit block_oracle(std::size_t blocks, std::uint8_t initial)
        : latest(blocks, initial)
        , allowed(blocks, {initial})
    {
    }

    void write(block_volume& b, std::uint64_t lba, std::uint8_t value)
    {
        allowed[lba].insert(value);
        b.write(lba, byte_buffer(4096, value));
        latest[lba] = value;
        // The D8 build acknowledges every write as durable (RFC 0023 2.5).
        if constexpr (per_request_durability)
        {
            allowed[lba] = {value};
        }
    }

    void flush(block_volume& b)
    {
        b.flush();
        for (std::size_t lba = 0; lba < latest.size(); ++lba)
        {
            allowed[lba] = {latest[lba]};
        }
    }
};
} // namespace

// F6 (RFC 0023 10.3): a cut at every event of cross-group translated writes, GC resets with unflushed
// copies, FLUSHes, and a pool move of a zone holding unflushed appends. Every recovered block holds a
// value 2.3 allows, which also shows B1: a reset segment the durable map still referenced would read
// as zeros or fail its record check. The recovered pool then finishes the move and accepts writes.
void pool_block_contract_faults(unsigned layout)
{
    const auto config = layouts.at(layout);
    constexpr std::uint32_t blocks = 6;
    // 160 data sectors per zone: 17 legacy 512 B records, so GC runs within a few rounds.
    pool_rig base({config, config}, 160 / (config.members - config.parity()));
    {
        std::shared_ptr<storage_pool> p = storage_pool::create(base.create(0), "f6");
        p->add_group(base.create(1));
        // "z" lands in group 0 and "y" in group 1, then the translated segments alternate between the
        // groups, so writes and GC copies cross groups. "z" moves to group 1, whose flush the catalog
        // commit does not cover, and "y" to group 0, whose source flush it does not cover either.
        p->create_volume("z", 1);
        p->create_volume("y", 1);
        p->create_volume("b", 5);
        block_volume b(p, "b", blocks);
        b.write(0, byte_buffer(std::size_t{blocks} * 4096, 1));
        p->append("z", 0, byte_buffer(512, 7));
        p->append("y", 0, byte_buffer(512, 5));
        b.flush();
    }
    std::size_t reclaimed = 0;
    auto act = [&](storage_pool& p, block_volume& b, block_oracle& o)
    {
        std::uint8_t value = 1;
        for (unsigned round = 0; round < 4; ++round)
        {
            for (std::uint64_t lba = 0; lba < blocks; ++lba)
            {
                o.write(b, lba, ++value);
                if (lba == 2 && round % 2)
                {
                    o.flush(b);
                }
            }
            if (round == 1)
            {
                // Unflushed appends, then a move: begin_move makes the source durable before the
                // catalog freezes it, and the copy before the catalog points to it (5.4).
                p.append("z", 0, byte_buffer(512, 9));
                p.begin_move("z", 0, p.groups()[1].id);
                finish_pool_move(p);
            }
            if (round == 3)
            {
                p.append("y", 0, byte_buffer(512, 6));
                p.begin_move("y", 0, p.groups()[0].id);
                finish_pool_move(p);
            }
            // Reclaim a victim whose live records were just copied and never flushed: the GC reset
            // flushes the pool first (B1).
            if (b.start_gc())
            {
                for (unsigned step = 0; step < 64 && b.gc_status(); ++step)
                {
                    reclaimed += b.step_gc(256, 4).reclaimed;
                }
            }
        }
        o.flush(b);
    };
    std::size_t events = 0;
    {
        pool_rig control(base);
        std::shared_ptr<storage_pool> p = control.pool();
        block_volume b(p, "b");
        block_oracle o(blocks, 1);
        act(*p, b, o);
        check(
            b.read(0, 1) == byte_buffer(4096, o.latest[0]) && reclaimed >= 2
                && p->volumes().at("z").extents[0].group == 1 && p->volumes().at("y").extents[0].group == 0,
            "F6 control run reclaims segments and moves both zones"
        );
        events = control.scheduler->events;
    }
    std::size_t scenarios = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::torn, fault_kind::dropped, fault_kind::io_error})
    {
        // Crashes and tears cut every event, dropped writes and I/O errors every third one.
        // RAID6 has the most events per run: it cuts every second event, and every sixth.
        const std::size_t stride = std::size_t{fault == fault_kind::crash_before || fault == fault_kind::torn ? 1U : 3U}
                                   * (layout == 2 ? 2U : 1U);
        for (std::size_t point = fault == fault_kind::io_error; point <= events; point += stride)
        {
            pool_rig cut(base);
            block_oracle o(blocks, 1);
            bool moved = false;
            bool moved_back = false;
            {
                std::shared_ptr<storage_pool> p = cut.pool();
                block_volume b(p, "b");
                cut.scheduler->plan = fault_plan{point, fault, 511};
                try
                {
                    act(*p, b, o);
                }
                catch (const power_cut_event&)
                {
                }
                catch (const error& e)
                {
                    check(e.code == errc::io, "F6 faults fail with an I/O error");
                    // A failed commit poisons what it touched: no later FLUSH succeeds (2.7).
                    bool rejected = false;
                    try
                    {
                        b.flush();
                    }
                    catch (const error& flush_error)
                    {
                        rejected = flush_error.code == errc::io;
                    }
                    check(rejected, "F6: FLUSH fails with EIO after an injected I/O error");
                }
                moved = p->volumes().at("z").extents[0].group == 1 && !p->move_status();
                moved_back = p->volumes().at("y").extents[0].group == 0 && !p->move_status();
            }
            std::set<std::string> missing;
            if (point % 2)
            {
                for (std::size_t g = 0; g < 2; ++g)
                {
                    for (std::uint32_t j = 0; j < config.parity(); ++j)
                    {
                        missing.insert(cut.groups[g].metadata[(point + g + j) % config.members]->identity);
                    }
                }
            }
            cut.restart(missing);
            {
                std::shared_ptr<storage_pool> p = cut.pool(2, false, false);
                block_volume b(p, "b");
                for (std::uint64_t lba = 0; lba < blocks; ++lba)
                {
                    auto value = b.read(lba, 1);
                    check(
                        std::ranges::any_of(o.allowed[lba], [&](auto v) { return value == byte_buffer(4096, v); }),
                        "F6: a recovered block holds its flushed, a later or an in-flight value (2.3)"
                    );
                }
                check(p->read("z", 0, 1) == byte_buffer(512, 7), "F6: flushed appends survive a pool move");
                const auto second = p->read("z", 1, 1);
                check(
                    second == byte_buffer(512, 9) || (!moved && second == byte_buffer(512)),
                    "F6: a completed move holds the appends its start made durable"
                );
                check(p->read("y", 0, 1) == byte_buffer(512, 5), "F6: flushed appends survive a move to group 0");
                const auto back = p->read("y", 1, 1);
                check(
                    back == byte_buffer(512, 6) || (!moved_back && back == byte_buffer(512)),
                    "F6: a completed move to group 0 holds the appends its start made durable"
                );
                if (missing.empty())
                {
                    b.scrub();
                }
            }
            cut.restart();
            std::shared_ptr<storage_pool> p = cut.pool(2, true);
            if (p->move_status())
            {
                p->pause_move(false);
                finish_pool_move(*p);
            }
            block_volume b(p, "b");
            for (std::uint64_t lba = 0; lba < blocks; ++lba)
            {
                b.write(lba, byte_buffer(4096, static_cast<std::uint8_t>(200 + lba)));
            }
            b.flush();
            pool_rig reopened(cut);
            std::shared_ptr<storage_pool> q = reopened.pool();
            block_volume c(q, "b");
            check(
                c.read(0, 1) == byte_buffer(4096, 200) && c.read(blocks - 1, 1) == byte_buffer(4096, 200 + blocks - 1),
                "F6: the recovered pool accepts and closes new writes"
            );
            check(
                q->read("z", 0, 1) == byte_buffer(512, 7) && q->read("y", 0, 1) == byte_buffer(512, 5),
                "F6: the resumed moves keep their zones"
            );
            ++scenarios;
        }
    }
    std::cout << "  " << events << " events, " << scenarios << " GC, cross-group write and pool move cut scenarios\n";
}
} // namespace tau::shora::test

namespace tau::shora::test
{
// Review probe (S1-8b): a data group commits translated records with FUA while their map change waits
// in group 0 for a FLUSH. After a crash those records lead the durable map. When a pool move carries
// their zone into group 0 before the volume reopens, they must still be dead space, for legacy and
// packed records, a short and a long unflushed run.
void pool_block_dead_space_move()
{
    for (bool packed : {false, true})
    {
        for (unsigned writes : {2U, 40U})
        {
            pool_rig rig({layouts[1], layouts[1]});
            std::array<std::uint8_t, 4> latest{11, 11, 11, 11};
            {
                std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "dead-space");
                // Allocation prefers the group with the fewest zones: "filler" stays in group 0, "b" lands
                // in group 1.
                pool->create_volume("filler", 5);
                pool->add_group(rig.create(1));
                pool->create_volume("b", 4);
                block_volume b(pool, "b", 4, packed);
                b.write(0, byte_buffer(std::size_t{4} * 4096, 11));
                b.flush();
                for (unsigned i = 0; i < writes; ++i)
                {
                    latest.at(i % 4) = static_cast<std::uint8_t>(20 + i);
                    b.write(i % 4, byte_buffer(4096, latest.at(i % 4)));
                }
            }
            pool_rig crashed(rig); // drops the unflushed map changes in group 0
            {
                std::shared_ptr<storage_pool> pool = crashed.pool();
                const auto zones = pool->report_volume("b");
                std::uint32_t lead = 1;
                for (std::uint32_t z = 1; z < zones.size(); ++z)
                {
                    if (zones[z].wp - zones[z].start > zones[lead].wp - zones[lead].start)
                    {
                        lead = z;
                    }
                }
                check(pool->volumes().at("b").extents[lead].group == 1, "the leading zone starts in group 1");
                pool->begin_move("b", lead, pool->groups()[0].id);
                finish_pool_move(*pool);
                check(pool->volumes().at("b").extents[lead].group == 0, "the leading zone moved to group 0");
                pool->close();
            }
            crashed.restart();
            std::shared_ptr<storage_pool> pool = crashed.pool();
            block_volume b(pool, "b");
            // Every unflushed write left one record ahead of the durable map; D8 left none.
            check(
                b.recovery_stats().records_read == 0
                    && b.recovery_stats().dead_records == (per_request_durability ? 0U : writes),
                "recovery accounts each unpublished record as dead space"
            );
            // The D8 build commits every write with its map change (RFC 0023 2.5).
            for (std::uint64_t lba = 0; lba < 4; ++lba)
            {
                const auto expected = per_request_durability ? latest.at(lba) : std::uint8_t{11};
                check(
                    b.writable() && b.read(lba, 1) == byte_buffer(4096, expected),
                    "records a moved zone holds beyond the durable map are dead space"
                );
            }
            b.write(1, byte_buffer(4096, 99));
            b.flush();
            b.scrub();
            check(b.read(1, 1) == byte_buffer(4096, 99), "the volume accepts writes after the dead space");
        }
    }
}
} // namespace tau::shora::test

namespace tau::shora::test
{
// RFC 0023 2.7 at pool scope: a FLUSH that fails in one group poisons the whole pool, so a write to
// another, healthy group fails with EIO too, as does every later pool read, FLUSH and close.
void pool_flush_failure_poisons()
{
    if constexpr (per_request_durability)
    {
        return; // D8 writes commit themselves: FLUSH and close find nothing to fail on
    }
    for (bool closing : {false, true})
    {
        pool_rig rig({layouts[1], layouts[1]});
        std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "poison");
        pool->create_volume("healthy", 1); // group 0
        pool->add_group(rig.create(1));
        pool->create_volume("failing", 1); // group 1
        check(
            pool->volumes().at("healthy").extents[0].group == 0 && pool->volumes().at("failing").extents[0].group == 1,
            "poison fixture places one volume per group"
        );
        pool->append("healthy", 0, byte_buffer(512, 3));
        pool->append("failing", 0, byte_buffer(512, 5));
        // FLUSH and close commit group 1 first; its first journal write fails.
        rig.scheduler->events = 0;
        rig.scheduler->plan = fault_plan{0, fault_kind::io_error, 511};
        auto eio = [](const auto& operation)
        {
            try
            {
                operation();
            }
            catch (const error& e)
            {
                return e.code == errc::io;
            }
            return false;
        };
        check(
            eio([&] { closing ? pool->close() : pool->flush(); }),
            "a FLUSH or close failing in group 1 fails with EIO"
        );
        rig.scheduler->plan.reset();
        check(
            eio([&] { pool->append("healthy", 0, byte_buffer(512, 7)); }),
            "after a failed FLUSH or close, a write to the healthy group fails with EIO"
        );
        check(
            eio([&] { (void)pool->read("healthy", 0, 1); }),
            "after a failed FLUSH or close, pool reads fail with EIO"
        );
        check(eio([&] { pool->flush(); }) && eio([&] { pool->close(); }), "a poisoned pool refuses FLUSH and close");
    }
}
} // namespace tau::shora::test
