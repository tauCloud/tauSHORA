// Native format v8 (RFC 0023 S1-7a): feature bits, the journal descriptor, the creation layout of the
// auxiliary area, and the refusal of v5-v7 media.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <algorithm>
#include <string_view>

namespace tau::shora::test
{
namespace
{
template <class F>
void fails_with(errc code, F&& f, const char* message)
{
    bool matched = false;
    try
    {
        f();
    }
    catch (const error& e)
    {
        matched = e.code == code;
    }
    check(matched, message);
}

void open_array(native_rig& rig)
{
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
}

// Commits `payload` as the durable checkpoint, with valid store CRCs and certificates.
void store_payload(native_rig& rig, std::span<const std::uint8_t> payload)
{
    rig.restart();
    auto store = checkpoint_store::assemble(rig.metadata.devices);
    store.commit(payload);
}

byte_buffer durable_payload(native_rig& rig)
{
    rig.restart();
    return checkpoint_store::assemble(rig.metadata.devices, false).payload();
}

// Offset of the first byte after the "tauSHORA-journal" marker.
std::size_t journal_descriptor_offset(const byte_buffer& payload)
{
    encoder marker;
    marker.string("tauSHORA-journal");
    auto it = std::search(payload.begin(), payload.end(), marker.bytes.begin(), marker.bytes.end());
    check(it != payload.end(), "v8 payload carries the journal descriptor");
    return static_cast<std::size_t>(it - payload.begin()) + marker.bytes.size();
}

void patch(byte_buffer& payload, std::size_t at, const encoder& value)
{
    std::copy(value.bytes.begin(), value.bytes.end(), payload.begin() + static_cast<std::ptrdiff_t>(at));
}

encoder u32_value(std::uint32_t v)
{
    encoder e;
    e.u32(v);
    return e;
}

encoder u64_value(std::uint64_t v)
{
    encoder e;
    e.u64(v);
    return e;
}

// The descriptor fields after the marker: version u32, region_offset u64, region_bytes u64,
// replicas u8, epoch u64, next_lsn u64, membership u64, then five u32 fields.
constexpr std::size_t at_region_offset = 4, at_replicas = 20, at_epoch = 21, at_membership = 37, at_group_max = 45,
                      at_dirty = 49, at_open = 53, at_active = 57, at_spares = 61;
} // namespace

void native_format_tests()
{
    // Creation layout and descriptor on the standard rig: {512, 32, 28, 2, 4}, 4 physical zones.
    native_rig rig({raid_layout::raid5, 3});
    stripe_journal_layout layout;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 2, 1024, true);
        layout = array.journal_layout();
        check(array.checkpoint_sequence() == layout.epoch, "every checkpoint starts a journal epoch");
        check(
            layout.region_offset % 1_MiB == 0 && layout.region_offset >= 1_MiB && layout.region_bytes == 4_MiB
                && layout.replicas == 2 && layout.next_lsn == 1 && layout.group_max_bytes == 1_MiB,
            "the journal region follows the checksum arena with the 4 MiB minimum"
        );
        check(
            layout.logical_max_open == 2 && layout.logical_max_active == 3 && layout.reserved_spares == 2,
            "the scaled defaults keep the rig's open and active limits"
        );
        check(layout.dirty_page_limit > 0 && layout.dirty_page_limit < 4096, "the deferred reserve scales down");
        array.create_volume("v", 2);
        array.append_volume("v", 0, byte_buffer(1024 + 512, 7));
        auto lease = array.acquire_volume("v");
        array.create_index("v", "user", 16, 16, lease);
        check(
            array.journal_layout().epoch == checkpoint_store::assemble(rig.metadata.devices, false).sequence(),
            "the epoch follows each checkpoint"
        );
    }
    {
        rig.restart();
        auto store = checkpoint_store::assemble(rig.metadata.devices);
        const auto sequence = store.sequence();
        const auto membership = store.membership_epoch();
        stripe_array array(std::move(store), rig.devices);
        auto reopened = array.journal_layout();
        check(
            reopened.region_offset == layout.region_offset && reopened.region_bytes == layout.region_bytes
                && reopened.dirty_page_limit == layout.dirty_page_limit && reopened.epoch == sequence + 1
                && reopened.membership == membership && reopened.logical_max_active == 3,
            "the descriptor survives reassembly, and the recovery checkpoint starts an epoch (J4)"
        );
        check(array.read_volume("v", 0, 3) == byte_buffer(1024 + 512, 7), "v8 data survives reassembly");
        check(array.has_index("user"), "user index reassembles");
    }
    // The format header: version 8 and the rotate feature bit.
    const auto payload = durable_payload(rig);
    decoder header{payload};
    check(header.string() == "tauSHORA-native" && header.u32() == 8, "native checkpoints are v8");
    const auto version_at = header.pos - 4;
    check(header.u32() == 2, "rotating RAID5 sets feature bit 1 only");
    // User arenas are placed after the journal region (3.2).
    {
        encoder entry;
        entry.string("user");
        entry.string("v");
        auto it = std::search(payload.begin(), payload.end(), entry.bytes.begin(), entry.bytes.end());
        check(it != payload.end(), "the index directory lists the user index");
        decoder arena{std::span(payload).subspan(static_cast<std::size_t>(it - payload.begin()) + entry.bytes.size())};
        check(arena.u64() == layout.region_offset + layout.region_bytes, "user arenas follow the journal region");
    }

    // v5-v7 are refused with unsupported, as is any other version or an unknown feature bit.
    for (std::uint32_t version : {5U, 6U, 7U, 10U, 0U})
    {
        auto changed = payload;
        patch(changed, version_at, u32_value(version));
        native_rig copy(rig);
        store_payload(copy, changed);
        fails_with(errc::unsupported, [&] { open_array(copy); }, "old and unknown native versions are unsupported");
    }
    {
        auto changed = payload;
        patch(changed, version_at, u32_value(9));
        native_rig copy(rig);
        store_payload(copy, changed);
        rejects([&] { open_array(copy); }); // A v8 body alone is never a v9 page directory.
    }
    {
        auto changed = payload;
        patch(changed, version_at + 4, u32_value(2 | 4));
        native_rig copy(rig);
        store_payload(copy, changed);
        fails_with(errc::unsupported, [&] { open_array(copy); }, "unknown feature bits are unsupported");
    }
    {
        auto changed = payload;
        patch(changed, version_at + 4, u32_value(2 | 1));
        native_rig copy(rig);
        store_payload(copy, changed);
        // Compact tails are the same layout below 1024 physical zones.
        open_array(copy);
    }

    // Journal descriptor validation.
    const auto descriptor = journal_descriptor_offset(payload);
    {
        auto changed = payload;
        patch(changed, descriptor, u32_value(2));
        native_rig copy(rig);
        store_payload(copy, changed);
        fails_with(errc::unsupported, [&] { open_array(copy); }, "unknown journal descriptor versions are unsupported");
    }
    {
        auto changed = payload;
        changed[descriptor - 1] ^= 1; // the marker itself
        native_rig copy(rig);
        store_payload(copy, changed);
        fails_with(errc::corrupt, [&] { open_array(copy); }, "the journal descriptor is mandatory");
    }

    struct mutation
    {
        std::size_t at;
        encoder value;
        errc code;
        const char* message;
    };

    const auto& durable = layout;
    std::vector<mutation> mutations{
        {at_region_offset, u64_value(durable.region_offset + 4096), errc::corrupt, "the region is 1 MiB aligned"},
        {at_region_offset, u64_value(0), errc::corrupt, "the region does not overlap the tails or arenas"},
        {at_region_offset, u64_value(64_MiB), errc::no_space, "the region lies within the auxiliary area"},
        {at_region_offset + 8, u64_value(durable.region_bytes + 4096), errc::corrupt, "the region is whole MiB"},
        {at_region_offset + 8, u64_value(64_MiB), errc::no_space, "the region fits the auxiliary area"},
        {at_region_offset + 8,
         u64_value(durable.region_bytes + 1_MiB),
         errc::corrupt,
         "the region does not overlap the user arena behind it"},
        {at_epoch, u64_value(1000), errc::corrupt, "the epoch is not ahead of the store"},
        {at_epoch, u64_value(0), errc::corrupt, "the epoch is a store sequence"},
        {at_epoch + 8, u64_value(0), errc::corrupt, "LSNs start at 1"},
        {at_membership, u64_value(5), errc::corrupt, "the journal membership is not ahead of the store"},
        {at_group_max, u32_value(2_MiB), errc::corrupt, "groups are at most a quarter of the region"},
        {at_group_max, u32_value(1000), errc::corrupt, "groups are whole 4 KiB blocks"},
        {at_dirty, u32_value(durable.dirty_page_limit - 1), errc::corrupt, "the arena holds the deferred reserve"},
        {at_dirty, u32_value(0), errc::corrupt, "the dirty page limit is positive"},
        {at_open, u32_value(0), errc::corrupt, "the logical open cap is positive"},
        {at_open, u32_value(3), errc::corrupt, "the logical open cap is within the device's"},
        {at_active, u32_value(0), errc::corrupt, "the logical active cap is never 0"},
        {at_active, u32_value(4), errc::corrupt, "the logical active cap keeps a device reserve"},
        {at_spares, u32_value(0), errc::corrupt, "one spare is always reserved"},
        {at_spares, u32_value(3), errc::corrupt, "at most two spares are reserved"},
    };
    {
        encoder replicas;
        replicas.u8(3);
        mutations.push_back({at_replicas, replicas, errc::corrupt, "replicas match the layout"});
    }
    for (const auto& m : mutations)
    {
        auto changed = payload;
        patch(changed, descriptor + m.at, m.value);
        native_rig copy(rig);
        store_payload(copy, changed);
        fails_with(m.code, [&] { open_array(copy); }, m.message);
    }

    // A region inside a checksum arena that crosses 1 MiB overlaps it: 1 MiB zones of 512 B stripes.
    {
        native_rig large({raid_layout::mirror, 2}, 512, 6);
        for (auto& m : large.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{512, 2048, 2048, 0, 0}, 6);
        }
        large.restart();
        stripe_journal_layout placed;
        {
            stripe_array array(large.metadata.create(), large.devices, 5, 512);
            placed = array.journal_layout();
        }
        check(placed.region_offset >= 2_MiB, "the checksum arena crosses 1 MiB");
        auto changed = durable_payload(large);
        patch(changed, journal_descriptor_offset(changed) + at_region_offset, u64_value(1_MiB));
        native_rig copy(large);
        store_payload(copy, changed);
        fails_with(errc::corrupt, [&] { open_array(copy); }, "the region does not overlap the checksum arena");
    }

    // Growth takes reserved spares down to the one that always remains.
    {
        native_rig grow({raid_layout::raid5, 3});
        {
            stripe_array array(grow.metadata.create(), grow.devices, 2, 1024);
            check(array.journal_layout().reserved_spares == 2, "4 physical / 2 logical zones reserve two spares");
            array.grow_pool(1);
            check(array.journal_layout().reserved_spares == 1, "growth clamps the reserved spares");
        }
        grow.restart();
        {
            stripe_array array(checkpoint_store::assemble(grow.metadata.devices), grow.devices);
            check(array.journal_layout().reserved_spares == 1, "the clamped spares are durable");
        }
        auto changed = durable_payload(grow);
        patch(changed, journal_descriptor_offset(changed) + at_spares, u32_value(2));
        native_rig copy(grow);
        store_payload(copy, changed);
        fails_with(errc::corrupt, [&] { open_array(copy); }, "reserved spares never exceed the real ones");
    }

    // Unlimited devices get the cap of 128; 6 physical / 5 logical zones keep one spare.
    {
        native_rig wide({raid_layout::mirror, 2});
        for (auto& m : wide.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{512, 512, 512, 0, 0}, 6);
        }
        wide.restart();
        stripe_array array(wide.metadata.create(), wide.devices, 5, 64_KiB);
        auto caps = array.journal_layout();
        check(
            caps.logical_max_open == 128 && caps.logical_max_active == 128 && caps.reserved_spares == 1,
            "unlimited devices advertise 128 open and active zones"
        );
    }
    // HC620-like limits: 128 open and active zones advertise 125.
    {
        native_rig hc({raid_layout::stripe, 2});
        for (auto& m : hc.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{512, 32, 28, 128, 128}, 4);
        }
        hc.restart();
        stripe_array array(hc.metadata.create(), hc.devices, 2, 1024);
        auto caps = array.journal_layout();
        check(
            caps.logical_max_open == 125 && caps.logical_max_active == 125 && caps.reserved_spares == 2,
            "a 128-zone device keeps three zones of headroom"
        );
        check(caps.replicas == 1, "RAID0 keeps one journal copy");
    }

    // Explicit journal options, and their bounds.
    {
        native_rig small({raid_layout::raid10, 4});
        array_options options;
        options.journal_bytes = 2_MiB;
        options.group_max_bytes = 256_KiB;
        options.dirty_page_limit = 8;
        {
            stripe_array array(small.metadata.create(), small.devices, 2, 1024, false, options);
            auto chosen = array.journal_layout();
            check(
                chosen.region_bytes == 2_MiB && chosen.group_max_bytes == 256_KiB && chosen.dirty_page_limit == 8
                    && chosen.replicas == 2,
                "creation records the journal options"
            );
        }
        open_array(small);
        {
            // 42 checksum keys need a 1-level tree: two root paths are 4 pages.
            native_rig other({raid_layout::mirror, 2});
            array_options shallow;
            shallow.dirty_page_limit = 3;
            fails_with(
                errc::invalid,
                [&] { stripe_array array(other.metadata.create(), other.devices, 2, 1024, false, shallow); },
                "the dirty page limit holds two root paths"
            );
        }
        for (auto bad : {std::pair<std::uint64_t, std::uint32_t>{2_MiB, 1_MiB}, {3_MiB - 4096, 4096}, {64_MiB, 4096}})
        {
            native_rig other({raid_layout::mirror, 2});
            array_options invalid;
            invalid.journal_bytes = bad.first;
            invalid.group_max_bytes = bad.second;
            rejects([&] { stripe_array array(other.metadata.create(), other.devices, 2, 1024, false, invalid); });
        }
    }

    // The default journal needs room: 4 MiB behind the checksum arena.
    {
        native_rig tight({raid_layout::mirror, 2});
        for (auto& m : tight.metadata.media)
        {
            m->bytes.resize(checkpoint_store::media_size + 4_MiB);
        }
        tight.restart();
        fails_with(
            errc::no_space,
            [&] { stripe_array array(tight.metadata.create(), tight.devices, 2, 1024); },
            "creation needs room for the journal region"
        );
    }

    // A replacement must hold the journal region, not just the tails and arenas.
    {
        native_rig base({raid_layout::mirror, 2});
        stripe_journal_layout placed;
        {
            stripe_array array(base.metadata.create(), base.devices, 2, 1024);
            array.create_volume("v", 1);
            array.append_volume("v", 0, byte_buffer(512, 9));
            placed = array.journal_layout();
        }
        native_replacement_rig short_rig(base);
        for (auto& [slot, media] : short_rig.replacement_metadata)
        {
            (void)slot;
            media = std::make_shared<media_image>(
                media->identity,
                checkpoint_store::media_size + placed.region_offset + placed.region_bytes - 4096
            );
        }
        short_rig.restart();
        {
            stripe_array array(checkpoint_store::assemble(short_rig.base.metadata.devices), short_rig.base.devices);
            fails_with(
                errc::no_space,
                [&] { array.begin_replacement(short_rig.replacements); },
                "a replacement without room for the journal is refused"
            );
        }
        native_replacement_rig fits(base);
        for (auto& [slot, media] : fits.replacement_metadata)
        {
            (void)slot;
            media = std::make_shared<media_image>(
                media->identity,
                checkpoint_store::media_size + placed.region_offset + placed.region_bytes
            );
        }
        fits.restart();
        stripe_array array(checkpoint_store::assemble(fits.base.metadata.devices), fits.base.devices);
        array.begin_replacement(fits.replacements);
        check(array.rebuild_status().has_value(), "a replacement that holds the journal region is enrolled");
    }
}
} // namespace tau::shora::test
