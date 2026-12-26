#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
constexpr auto volume = "vol";
constexpr auto index_id = "fs/vol";

void put32(byte_buffer& bytes, std::size_t at, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        bytes.at(at + i) = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

byte_buffer raw_slot(stripe_array& array, std::uint32_t slot)
{
    byte_buffer raw;
    for (unsigned i = 0; i < 2; ++i)
    {
        auto half = array.index_get(index_id, 2ULL * slot + i).value();
        raw.insert(raw.end(), half.begin(), half.end());
    }
    return raw;
}

// Submit a valid lower-layer transaction. Structural tests deliberately
// preserve the slot envelope to exercise checks beyond the outer CRC.
void damage(stripe_array& array, std::uint32_t slot, unsigned at, std::uint8_t delta = 1, bool seal = true)
{
    auto raw = raw_slot(array, slot);
    raw.at(at) ^= delta;
    if (seal)
    {
        put32(raw, 60, slot);
        put32(raw, 60, crc32c(raw));
    }
    std::array<paged_index::index_change, 2> changes{};
    for (unsigned i = 0; i < 2; ++i)
    {
        paged_index::index_payload payload{};
        std::ranges::copy(std::span(raw).subspan(32ULL * i, 32), payload.begin());
        changes[i] = {2ULL * slot + i, payload};
    }
    array.index_apply(volume, index_id, changes, {}, array.acquire_volume(volume));
}

void context_damage(stripe_array& array, std::size_t field, std::uint32_t value, bool seal = true)
{
    auto raw = unframe(array.index_context(index_id));
    decoder d{raw};
    d.string();
    d.u32();
    d.string();
    d.u64();
    d.u64();
    put32(raw, d.pos + 4 * field, value);
    auto record = frame(raw);
    if (!seal)
    {
        record.back() ^= 1;
    }
    array.index_apply(volume, index_id, {}, record, array.acquire_volume(volume));
}

void seed(native_rig& rig, std::uint32_t version, bool pending = false)
{
    for (auto& media : rig.media)
    {
        media = std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{4096, 64, 64, 0, 0}, 7);
    }
    rig.restart();
    array_options options;
    options.format_version = version == 2 ? 8 : 9;
    stripe_array array(rig.metadata.create(), rig.devices, 5, 4096, false, options);
    array.create_volume(volume, 5);
    {
        shora_fs fs(array, volume, mode::format, 0, version);
        fs.write(fs.create("a").ino, 0, byte_buffer(128_KiB, 1));
        fs.write(fs.create("b").ino, 0, byte_buffer(4_KiB, 1));
        fs.write(fs.create("old").ino, 0, byte_buffer(4_KiB, 2));
        fs.unlink("old");
        fs.sync();
        rejects([&] { shora_fs::fsck(array, volume, true); });
    }
    if (pending)
    {
        damage(array, 2, 53, 1);     // AVL height 1 -> 0
        damage(array, 3, 10);        // Partial CRC
        damage(array, 1, 59);        // Padding
        context_damage(array, 1, 7); // Exact live prefix, missing dead slots
    }
    array.checkpoint();
}

void verify(stripe_array& array, std::uint32_t version)
{
    shora_fs fs(array, volume, mode::check);
    check(
        fs.format_version() == version && fs.entry_count() == 2 && !fs.lookup("old")
            && fs.read(2, 0, 128_KiB) == byte_buffer(128_KiB, 1) && fs.read(3, 0, 4_KiB) == byte_buffer(4_KiB, 1),
        "fsck preserves namespace, data and tombstones"
    );
}

void repair_derived(std::uint32_t version)
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    seed(rig, version, version == 3);
    rig.restart();
    const auto expected = version == 3 ? 4U : 2U;
    if (version == 2)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        damage(array, 1, 59);
        context_damage(array, 1, 4);
        array.checkpoint();
    }
    rig.restart();
    std::uint64_t before = 0;
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
        auto events = rig.metadata.scheduler->events;
        const auto plan = shora_fs::fsck(array, volume);
        before = plan.transaction;
        check(
            plan.complete && !plan.clean() && plan.format_version == version && plan.planned == expected
                && !plan.repaired && plan.findings.size() == expected && plan.inodes == 2 && plan.extents == 2
                && plan.data_bytes == 132_KiB && plan.live_slots == (version == 3 ? 7U : 4U)
                && plan.free_slots == (version == 3 ? 3U : 2U),
            "read-only fsck reports all derived repairs"
        );
        rejects([&] { shora_fs::fsck(array, volume, true); });
        rejects([&] { shora_fs fs(array, volume, mode::check); });
        check(events == rig.metadata.scheduler->events, "fsck inspection writes no media");
    }
    rig.restart();
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        auto result = shora_fs::fsck(array, volume, true);
        check(
            result.clean() && result.transaction == before + 1 && result.repaired == expected,
            "single atomic fsck edit"
        );
        const auto events = rig.metadata.scheduler->events;
        result = shora_fs::fsck(array, volume, true);
        check(
            result.clean() && !result.repaired && result.transaction == before + 1
                && events == rig.metadata.scheduler->events,
            "idempotent fsck retry"
        );
        verify(array, version);
    }
    rig.restart({0});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    check(shora_fs::fsck(array, volume).clean(), "repair survives missing mirror");
    verify(array, version);
}

void repair_admission()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 64_MiB, {4096, 32, 28, 0, 0});
    array_options options;
    options.index_cache_id = index_id;
    options.index_cache_pages = 8192;
    auto array = rig.create(5, 4096, options);
    array->create_volume(volume, 4);
    const byte_buffer bytes(128_KiB, 0x22);
    {
        shora_fs fs(*array, volume, mode::format, 32, 3);
        fs.write(fs.create("a").ino, 0, bytes);
        fs.sync();
    }
    damage(*array, 1, 59);
    array->checkpoint();
    const auto before = shora_fs::fsck(*array, volume);
    check(before.complete && before.planned == 1, "missing derived repair");
    const auto blocked = [&]
    {
        const auto events = rig.metadata.scheduler->events;
        rejects([&] { shora_fs::fsck(*array, volume, true); });
        const auto plan = shora_fs::fsck(*array, volume);
        check(
            plan.complete && plan.planned == 1 && plan.transaction == before.transaction
                && events == rig.metadata.scheduler->events,
            "refused repair modified a busy array"
        );
    };
    rig.add_replacement(0);
    array->begin_replacement(rig.replacements);
    for (unsigned i = 0; !array->index_writable(index_id); ++i)
    {
        require(i < 128, errc::resource, "index enrollment stalled");
        array->step_rebuild(64_KiB);
    }
    check(!array->writable(), "fixture skipped the checksum enrollment window");
    blocked();
    for (unsigned i = 0; !array->writable(); ++i)
    {
        require(i < 128, errc::resource, "checksum enrollment stalled");
        array->step_rebuild(64_KiB);
    }
    array->pause_rebuild(true);
    blocked();
    array->pause_rebuild(false);
    for (unsigned i = 0; !array->step_rebuild(64_KiB); ++i)
    {
        require(i < 128, errc::resource, "rebuild stalled");
    }
    array->begin_maintenance(stripe_maintenance_kind::scrub);
    blocked();
    array->cancel_maintenance();
    const auto result = shora_fs::fsck(*array, volume, true);
    check(result.clean() && result.repaired == 1 && result.transaction == before.transaction + 1, "repair after jobs");
    auto cold = rig.fork(power_cut_policy::drop_all);
    auto recovered = cold.open(false, options);
    check(shora_fs::fsck(*recovered, volume).clean(), "accepted repair did not persist");
    shora_fs fs(*recovered, volume, mode::check);
    check(fs.read(2, 0, bytes.size()) == bytes, "repair following rebuild changed data");
}

void proof_chain()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    for (auto& media : rig.media)
    {
        media =
            std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{4096, 1024, 1024, 0, 0}, 7);
    }
    rig.restart();
    stripe_array array(rig.metadata.create(), rig.devices, 5, 16_KiB);
    array.create_volume(volume, 5);
    byte_buffer bytes(2_MiB + 13, 37);
    {
        shora_fs fs(array, volume, mode::format, 0, 3);
        fs.write(fs.create("offset").ino, 4_KiB, bytes);
        fs.sync();
        check(fs.extent_count(2) == 1, "long proof fixture");
    }
    for (auto slot : {3U, 4U, 5U})
    {
        damage(array, slot, 10);
    }
    auto result = shora_fs::fsck(array, volume, true);
    check(result.clean() && result.repaired == 3, "repair every damaged proof group");
    shora_fs fs(array, volume, mode::check);
    check(fs.read(2, 4_KiB, bytes.size()) == bytes, "non-aligned proof regeneration through the partial last page");
}

void context_only()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    seed(rig, 3);
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    context_damage(array, 1, UINT32_MAX);
    auto result = shora_fs::fsck(array, volume, true);
    check(result.clean() && result.repaired == 1, "context-only correction bounded by actual index entries");
    verify(array, 3);
}

void reject_unproven()
{
    native_rig source({raid_layout::mirror, 2}, 4096);
    seed(source, 3);
    auto refuse = [&](auto alter, std::string_view diagnostic)
    {
        native_rig rig(source);
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        damage(array, 5, 59); // A valid candidate is vetoed by any unsafe finding.
        alter(array);
        array.flush();
        const auto events = rig.metadata.scheduler->events;
        auto header = array.index_context(index_id);
        const auto original = raw_slot(array, 5);
        auto report = shora_fs::fsck(array, volume, true);
        check(
            !report.complete && !report.clean() && !report.repaired && !report.planned && !report.findings.empty()
                && report.findings.back().find(diagnostic) != std::string::npos,
            "unsafe repair must be rejected with diagnosis"
        );
        check(
            rig.metadata.scheduler->events == events && array.index_context(index_id) == header
                && raw_slot(array, 5) == original,
            "unsafe fsck cannot publish even a subset"
        );
    };
    refuse([](auto& a) { damage(a, 0, 17, 17); }, "missing directory");
    refuse([](auto& a) { damage(a, 0, 59); }, "slot padding");
    refuse([](auto& a) { damage(a, 8, 10, 1, false); }, "slot checksum");
    refuse([](auto& a) { damage(a, 0, 25); }, "out of range");
    refuse([](auto& a) { damage(a, 4, 25, 4); }, "duplicate metadata slot");
    refuse([](auto& a) { damage(a, 3, 1); }, "checkpoint owner");
    refuse([](auto& a) { damage(a, 6, 25, 32); }, "overlapping physical");
    refuse([](auto& a) { damage(a, 2, 33); }, "stale physical");
    refuse([](auto& a) { damage(a, 2, 41); }, "extent checksum");
    refuse([](auto& a) { damage(a, 3, 10, 1, false); }, "slot checksum");
    refuse([](auto& a) { context_damage(a, 0, 0); }, "orphaned");
    refuse([](auto& a) { context_damage(a, 1, 5); }, "out of range");
    refuse([](auto& a) { context_damage(a, 2, 8); }, "orphaned");
    refuse([](auto& a) { context_damage(a, 2, 7, false); }, "checksum");
}

void lost_journal()
{
    native_rig rig({raid_layout::mirror, 2}, 4096);
    seed(rig, 3);
    rig.restart();
    std::uint64_t offset = 0;
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, volume, mode::mount);
        array.checkpoint();
        offset = checkpoint_store::media_size + array.journal_layout().region_offset;
        fs.unlink("a");
        fs.sync();
        fs.create("next");
        fs.sync();
    }
    for (auto& member : rig.metadata.media)
    {
        std::fill_n(member->bytes.begin() + static_cast<std::ptrdiff_t>(offset), 4096, 0);
    }
    rig.restart();
    array_options force;
    force.accept_journal_loss = true;
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices, force);
    check(array.journal_loss(), "lost unlink journal fixture");
    const auto events = rig.metadata.scheduler->events;
    auto report = shora_fs::fsck(array, volume, true);
    check(
        !report.complete && !report.clean() && !report.planned && events == rig.metadata.scheduler->events,
        "fsck refuses to approve an old namespace before a proven journal gap"
    );
}

void cuts()
{
    native_rig source({raid_layout::mirror, 2}, 4096);
    seed(source, 3, true);
    bool returned = false;
    auto run = [&](native_rig& rig, std::optional<fault_plan> plan)
    {
        returned = false;
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        auto& scheduler = *rig.metadata.scheduler;
        const auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        auto report = shora_fs::fsck(array, volume, true);
        check(report.clean() && report.repaired == 4, "all fsck repairs succeeded");
        returned = true;
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(source);
    const auto sites = run(control, {});
    check(sites && returned, "fsck fault control");
    unsigned recoveries = 0;
    for (auto fault :
         {fault_kind::crash_before,
          fault_kind::crash_after,
          fault_kind::torn,
          fault_kind::dropped,
          fault_kind::io_error})
    {
        for (std::size_t i = 0; i < sites; ++i)
        {
            native_rig live(source);
            bool cut = false;
            try
            {
                run(live, fault_plan{i, fault, 29});
            }
            catch (const power_cut_event&)
            {
                cut = true;
            }
            catch (const error& e)
            {
                if (fault != fault_kind::io_error || e.code != errc::io)
                {
                    throw;
                }
                cut = true;
            }
            check(cut, "fsck cut fired");
            for (auto policy :
                 {power_cut_policy::drop_all, power_cut_policy::persist_all, power_cut_policy::random_subset})
            {
                auto image = live.fork(policy, 77 + i);
                {
                    stripe_array array(checkpoint_store::assemble(image.metadata.devices, false), image.devices);
                    auto result = shora_fs::fsck(array, volume);
                    check(
                        result.complete && (result.clean() || (!returned && result.planned == 4)),
                        "fsck cut leaves the whole previous or new state"
                    );
                }
                image.restart();
                stripe_array array(checkpoint_store::assemble(image.metadata.devices), image.devices);
                check(shora_fs::fsck(array, volume, true).clean(), "fsck after crash can resume");
                verify(array, 3);
                ++recoveries;
            }
        }
    }
    std::cout << "  shoraFS fsck sites=" << sites << " recovery checks=" << recoveries << '\n';
}
} // namespace

void shorafs_fsck_tests()
{
    repair_derived(2);
    repair_derived(3);
    repair_admission();
    context_only();
    proof_chain();
    reject_unproven();
    lost_journal();
    cuts();
}
} // namespace tau::shora::test
