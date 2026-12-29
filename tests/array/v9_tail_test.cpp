#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
constexpr std::uint64_t base = checkpoint_store::media_size;
constexpr std::size_t sector = 512;
constexpr physical_geometry small{sector, 8, 8, 0, 0};

array_options inline_options()
{
    array_options options;
    options.format_version = 9;
    options.staging = false;
    options.journal_bytes = 4_MiB;
    return options;
}

std::unique_ptr<stripe_array> indexed_array(v9_rig& rig, const array_options& options)
{
    auto a = rig.create(2, 2048, options);
    a->create_volume("v", 1);
    a->create_index("v", "map", 16, 16, {});
    return a;
}

// Ordinary reads copy the requested range under the zone lock. Retain
// the actual snapshot instead, using an explicit instantiation here so
// the array need not expose its private zone mapping to callers.
std::shared_ptr<const byte_buffer> snapshot_tail(const stripe_array& array);

template <auto snapshot>
struct snapshot_reader
{
    friend std::shared_ptr<const byte_buffer> snapshot_tail(const stripe_array& array)
    {
        return (array.*snapshot)(0).tail_value;
    }
};
template struct snapshot_reader<&stripe_array::snapshot>;

void retained_tail()
{
    v9_rig rig({raid_layout::mirror, 2}, 6, 16_MiB, small);
    auto a = indexed_array(rig, inline_options());
    byte_buffer expected(sector, 11);
    a->append(0, expected);
    const auto reader = snapshot_tail(*a);
    check(reader && *reader == expected, "reader took the original tail");
    a->flush();
    const auto commits = a->concurrency_stats().journal_transactions;
    const stripe_array::index_update edit{"map", {}, {1}};
    a->write_volume("v", 1, byte_buffer(sector, 22), {}, &edit);
    check(a->concurrency_stats().inline_tails == 1, "resident indexed extension installed at admission");
    check(*reader == expected, "indexed extension changed the retained tail");
    a->flush();
    check(a->concurrency_stats().journal_transactions == commits + 1, "commit the tail extension");
    check(*reader == expected, "commit changed the retained tail");
    expected.insert(expected.end(), sector, 22);
    check(a->read_volume("v", 0, 2) == expected, "new reader missed the extension");
}

void queued_tail(bool seal)
{
    v9_rig rig({raid_layout::mirror, 2}, 6, 16_MiB, small);
    auto options = inline_options();
    options.io = std::make_shared<io::engine>(io::backend::simulated, 17);
    auto a = indexed_array(rig, options);
    // Leave a one-sector suffix in the earlier ticket, with or without
    // a full stripe ahead of it. Only the synchronous write drives poll.
    byte_buffer first((seal ? a->stripe_bytes() : 0) + sector, 31);
    volume_request request;
    request.op = volume_op::write;
    request.data = first;
    auto view = a->open_view();
    view->submit(request);
    check(!request.completed && a->report_volume_zone("v", 0).wp == 0, "earlier ticket still pending");
    const stripe_array::index_update edit{"map", {}, {2}};
    a->write_volume("v", first.size() / sector, byte_buffer(sector, 42), {}, &edit);
    check(request.completed && request.result, "earlier ticket failed");
    byte_buffer expected = first;
    expected.insert(expected.end(), sector, 42);
    const auto blocks = static_cast<std::uint32_t>(expected.size() / sector);
    check(a->read_volume("v", 0, blocks) == expected, "indexed extension overtook the earlier ticket");
    check(a->concurrency_stats().pipelined == 1, "indexed extension must join the zone FIFO");
    a->flush();
    auto cut = rig.fork(power_cut_policy::drop_all);
    const auto cold = cut.open(false);
    check(
        cold->read_volume("v", 0, blocks) == expected && cold->index_context("map") == edit.context,
        "lost queued data or index edit on restart"
    );
}

void scratch_tail()
{
    v9_rig rig({raid_layout::mirror, 2}, 6, 16_MiB, small);
    auto options = inline_options();
    options.stripe_stage = std::make_shared<memory_device>(
        std::make_shared<media_image>("scratch", 4_KiB),
        std::make_shared<simulation_scheduler>()
    );
    auto a = indexed_array(rig, options);
    byte_buffer expected(sector, 51);
    a->append(0, expected);
    const stripe_array::index_update edit{"map", {}, {3}};
    a->write_volume("v", 1, byte_buffer(sector, 62), {}, &edit);
    expected.insert(expected.end(), sector, 62);
    check(a->read_volume("v", 0, 2) == expected, "live staged tail lost its prefix or extension");
    check(options.stripe_stage->read(0, expected.size()) == expected, "scratch missed the indexed extension");
    a->flush();
    const auto stats = a->concurrency_stats();
    check(
        !stats.inline_tails && stats.stripe_stage_reads && !stats.stripe_stage_corrupt && !stats.stripe_stage_errors,
        "commit must verify the queued scratch transfer"
    );
    auto cut = rig.fork(power_cut_policy::drop_all);
    check(cut.open(false)->read_volume("v", 0, 2) == expected, "recover the extended tail without scratch");
}

void capacity_and_reuse()
{
    constexpr std::uint32_t logical = 1027;
    constexpr std::uint32_t last = logical - 1;
    constexpr auto final_lba = static_cast<std::uint64_t>(last) * small.zone_blocks;
    const auto options = inline_options();
    // Limit open zones to 1,023 so that one admission fails after taking
    // the final tail reservation. A subsequent finish must allow a retry.
    v9_rig rig({raid_layout::mirror, 2}, logical + 4, 32_MiB, {sector, 8, 8, 1026, 1030});
    {
        auto a = rig.create(logical, 2048, options);
        check(
            a->logical_zone_limit() == logical && a->journal_layout().logical_max_open == 1023,
            "v9 high-zone fixture geometry"
        );
        for (std::uint32_t i = 0; i < 1023; ++i)
        {
            a->append(i, byte_buffer(sector, static_cast<std::uint8_t>(i % 251 + 1)));
        }
        rejects([&] { a->append(1023, byte_buffer(sector, 2)); });
        a->manage(0, zone_op::finish);
        a->append(1023, byte_buffer(sector, 2));
        a->manage(1, zone_op::close);
        a->checkpoint();
        // An aligned stripe must still work with all partial slots charged.
        a->append(1024, byte_buffer(2048, 3));
        const auto old = a->report_zones()[1024].wp;
        rejects([&] { a->append(1024, byte_buffer(sector, 4)); });
        check(a->report_zones()[1024].wp == old, "v9 saturation rejects before changing the write pointer");
        a->manage(1024, zone_op::close);
        // Closing and finishing partial zones keep their slot, sealing and
        // resetting release it, including for a logical address above 1023.
        a->append(1, byte_buffer(3 * sector, 5));
        a->manage(1, zone_op::close);
        a->append(1025, byte_buffer(sector, 6));
        a->manage(1025, zone_op::close);
        a->manage(0, zone_op::reset);
        a->append(last, byte_buffer(2048 + sector, 7), true);
        a->scrub();
    }
    rig.restart();
    {
        v9_rig staged(rig);
        auto batches = options;
        batches.staging = true;
        auto a = staged.open(true, batches);
        a->append(2, byte_buffer(3 * sector, 9));
        if (!per_request_durability)
        {
            // The stripe is still a volatile batch. Its predecessor can
            // still reach the next checkpoint and keeps the reservation.
            rejects([&] { a->append(0, byte_buffer(sector, 8)); });
        }
        a->flush();
        a->append(0, byte_buffer(sector, 8), true);
        a.reset();
        staged.restart();
        auto recovered = staged.open(false);
        check(
            recovered->read(0, 1) == byte_buffer(sector, 8) && recovered->read(17, 3) == byte_buffer(3 * sector, 9),
            "v9 a flushed staged seal releases one tail reservation"
        );
    }
    {
        auto a = rig.open(true, options);
        check(a->read(final_lba, 5) == byte_buffer(2048 + sector, 7), "recover high checksum key and journaled tail");
        rejects([&] { a->append(0, byte_buffer(sector, 8)); });
        a->append(last, byte_buffer(3 * sector, 7));
        a->append(0, byte_buffer(sector, 8));
        a->checkpoint();
        for (unsigned turn = 0; turn < 3; ++turn)
        {
            // Replace a saturated set without ever overwriting its live bank.
            for (auto i : {0U, 1025U})
            {
                a->append(i, byte_buffer(sector, static_cast<std::uint8_t>(turn + 21)));
                a->manage(i, zone_op::close);
            }
            for (unsigned i = 2; i < 1024; ++i)
            {
                a->append(i, byte_buffer(sector, static_cast<std::uint8_t>(turn + 21)));
            }
            a->checkpoint();
        }
        const auto keys = a->checksum_stats()->entries;
        check(keys == 1028 && a->read(final_lba, 8) == byte_buffer(4096, 7), "last checksum key reachable");
        a->manage(last, zone_op::reset);
        a->append(last, byte_buffer(4096, 19));
        a->checkpoint();
        check(a->checksum_stats()->entries == keys, "v9 reset reuses the existing checksum namespace");
    }
    rig.restart({0});
    auto a = rig.open(false);
    check(
        a->read(final_lba, 8) == byte_buffer(4096, 19) && a->read(0, 1) == byte_buffer(sector, 8)
            && a->read(1025 * 8ULL, 1) == byte_buffer(sector, 6),
        "v9 highest keys and pooled slots survive member loss"
    );
}

void stale_slot()
{
    v9_rig rig({raid_layout::mirror, 2}, 7, 16_MiB, small);
    const auto expected = byte_buffer(2 * sector, 27);
    byte_buffer stale;
    {
        auto a = rig.create(5, 2048, inline_options());
        a->append(3, byte_buffer(sector, 27));
        a->checkpoint();
        stale = rig.metadata.media[0]->read(base, 4_KiB);
        check(!unframe(stale).empty(), "first v9 tail takes the first available slot");
        a->append(3, byte_buffer(sector, 27));
        a->checkpoint();
        check(rig.metadata.media[0]->read(base, 4_KiB) == stale, "checkpoint protects the preceding tail slot");
        a->repair_zone(3);
        check(rig.metadata.media[0]->read(base, 4_KiB) != stale, "a later checkpoint reclaims the retired slot");
    }
    rig.restart();
    v9_rig damaged(rig);
    for (auto& member : damaged.metadata.media)
    {
        member->overwrite(base, stale);
    }
    rejects([&] { damaged.open(false); });
    rig.metadata.media[0]->overwrite(base, stale);
    {
        auto a = rig.open(false);
        check(a->read(24, 2) == expected, "a stale tail replica cannot override a newer record");
        rejects([&] { a->scrub(); });
    }
    rig.restart();
    {
        auto a = rig.open();
        a->repair_zone(3);
        a->scrub();
    }
    rig.restart({1});
    check(rig.open(false)->read(24, 2) == expected, "repair republishes the new pooled record on all replicas");
}

void interrupted_checkpoint()
{
    v9_rig source({raid_layout::mirror, 2}, 7, 16_MiB, small);
    {
        auto a = source.create(5, 2048, inline_options());
        a->append(3, byte_buffer(sector, 41));
        a->checkpoint();
    }
    source.restart();
    auto run = [&](v9_rig& rig, std::optional<fault_plan> fault)
    {
        auto a = rig.open(true, inline_options());
        a->append(3, byte_buffer(sector, 41), true);
        auto& scheduler = *rig.metadata.scheduler;
        const auto start = scheduler.events;
        if (fault)
        {
            fault->event += start;
            scheduler.plan = fault;
        }
        a->checkpoint();
        return scheduler.events - start;
    };
    v9_rig control(source);
    auto sites = run(control, {});
    check(sites > 0, "v9 checkpoint fault control");
    unsigned count = 0;
    for (auto kind : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::dropped, fault_kind::torn})
    {
        for (std::size_t i = 0; i < sites; ++i)
        {
            v9_rig live(source);
            bool fired = false;
            try
            {
                run(live, fault_plan{i, kind, 129});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "v9 pooled tail checkpoint cut fired");
            for (auto policy :
                 {power_cut_policy::drop_all, power_cut_policy::persist_all, power_cut_policy::random_subset})
            {
                auto image = live.fork(policy, 17 + i);
                auto a = image.open(false);
                check(
                    a->read(24, 2) == byte_buffer(2 * sector, 41),
                    "v9 preserve acknowledged tail across checkpoint cut"
                );
                ++count;
            }
        }
    }
    std::cout << "  v9 tail checkpoint sites=" << sites << " recovery checks=" << count << '\n';
}
} // namespace

void v9_tail_tests()
{
    retained_tail();
    queued_tail(false);
    queued_tail(true);
    if (!per_request_durability)
    {
        scratch_tail();
    }
    stale_slot();
    capacity_and_reuse();
    interrupted_checkpoint();
}
} // namespace tau::shora::test
