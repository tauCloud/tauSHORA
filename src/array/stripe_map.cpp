#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <numeric>

namespace tau::shora
{
namespace
{
constexpr std::uint64_t page_size = 4096;
constexpr std::uint64_t pair_bytes = 2 * page_size;

std::uint64_t page_offset(std::uint64_t offset, std::uint32_t slot)
{
    return checked_add(offset, checked_mul(slot, page_size));
}
} // namespace

std::uint64_t stripe_array::map_region_size(std::uint32_t physical_zones)
{
    require(physical_zones && physical_zones <= 65536, errc::bounds, "invalid native map domain");
    const auto bytes = 256_KiB + 200ULL * physical_zones;
    return (bytes + map_chunk - 1) / map_chunk * pair_bytes;
}

std::uint64_t stripe_array::map_region_offset() const
{
    return checked_add(journal_.region_offset, journal_.region_bytes);
}

byte_buffer stripe_array::map_page(const map_image& image, std::uint32_t page) const
{
    const auto& ref = image.directory[page];
    const auto start = page * map_chunk;
    const auto chunk =
        std::span(image.bytes).subspan(start, std::min<std::size_t>(map_chunk, image.bytes.size() - start));
    encoder e;
    e.bytes.reserve(page_size);
    e.string("tauSHORA-native-page");
    e.u32(1);
    e.string(store_.incarnation());
    e.u64(ref.generation);
    e.u64(image.offset);
    e.u32(page);
    e.u32(ref.slot);
    e.u32(static_cast<std::uint32_t>(chunk.size()));
    require(e.bytes.size() == page_size - map_chunk, errc::corrupt, "invalid native page header");
    e.bytes.insert(e.bytes.end(), chunk.begin(), chunk.end());
    e.bytes.resize(page_size);
    return std::move(e.bytes);
}

byte_buffer stripe_array::capture_map(
    map_capture& capture,
    std::vector<checkpoint_store::auxiliary_page>& pages,
    std::span<const std::uint8_t> refresh
) const
{
    auto& image = capture.image;
    image.bytes = encode();
    image.offset = map_region_offset();
    image.physical_zones = physical_zones_;
    image.membership = store_.membership_epoch();
    const auto count = (image.bytes.size() + map_chunk - 1) / map_chunk;
    require(count <= map_region_size(physical_zones_) / pair_bytes, errc::no_space, "native map exceeds page arena");
    image.directory.reserve(count);
    capture.writes.reserve(count);
    const auto generation = checked_add(store_.sequence(), 1);
    encoder root;
    root.string("tauSHORA-native");
    root.u32(native_format_version_v9);
    // Directory v2 can place unrelated changed chunks side by side.
    // Even slots retired by this capture stay busy until certification.
    image.pooled = checkpoint_only_ || durable_map_.pooled;
    std::vector<std::uint32_t> available;
    if (image.pooled)
    {
        std::vector<bool> used(map_region_size(physical_zones_) / page_size);
        for (const auto& old : durable_map_.directory)
        {
            used.at(old.slot) = true;
        }
        using run = std::pair<std::uint32_t, std::uint32_t>;
        std::vector<run> free;
        for (std::uint32_t i = 0; i < used.size();)
        {
            if (used[i])
            {
                ++i;
                continue;
            }
            const auto start = i;
            while (i < used.size() && !used[i])
            {
                ++i;
            }
            free.emplace_back(i - start, start);
        }
        std::ranges::sort(free, std::greater{}, &run::first);
        for (auto [length, start] : free)
        {
            for (std::uint32_t j = 0; j < length && available.size() < count; ++j)
            {
                available.push_back(start + j);
            }
        }
    }
    root.u32(image.pooled ? 2 : 1);
    root.u32(physical_zones_);
    root.u64(image.offset);
    root.u64(image.membership);
    root.u32(static_cast<std::uint32_t>(image.bytes.size()));
    root.u32(static_cast<std::uint32_t>(count));
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const auto* old = i < durable_map_.directory.size() ? &durable_map_.directory[i] : nullptr;
        const auto begin = i * map_chunk;
        const auto chunk = [begin](const map_image& source)
        {
            return std::span(source.bytes)
                .subspan(begin)
                .first(std::min<std::size_t>(map_chunk, source.bytes.size() - begin));
        };
        // Identical bytes may retain an older page. Never use CRC equality
        // as a change detector. Enrolling a new roster refreshes every page.
        if (old && (i >= refresh.size() || !refresh[i]) && image.membership == durable_map_.membership
            && std::ranges::equal(chunk(image), chunk(durable_map_)))
        {
            image.directory.push_back(*old);
        }
        else
        {
            const auto slot = image.pooled ? available.at(capture.writes.size()) : old ? (old->slot ^ 1U) : 2 * i;
            image.directory.push_back({generation, slot, 0});
            auto& bytes = capture.writes.emplace_back(map_page(image, i));
            image.directory.back().checksum = crc32c(bytes);
            pages.push_back({page_offset(image.offset, slot), bytes});
        }
        const auto& ref = image.directory.back();
        root.u64(ref.generation);
        root.u32(ref.slot);
        root.u32(ref.checksum);
    }
    require(
        root.bytes.size() <= checkpoint_store::max_payload - checkpoint_store::max_payload_suffix,
        errc::no_space,
        "native page directory exceeds root budget"
    );
    return std::move(root.bytes);
}

void stripe_array::decode_map_page(map_image& image, std::uint32_t page, std::span<const std::uint8_t> bytes) const
{
    const auto& ref = image.directory[page];
    const auto start = page * map_chunk;
    const auto length = std::min<std::size_t>(map_chunk, image.bytes.size() - start);
    require(bytes.size() == page_size && crc32c(bytes) == ref.checksum, errc::corrupt, "bad native map page checksum");
    decoder d{bytes};
    require(
        d.string() == "tauSHORA-native-page" && d.u32() == 1 && d.string() == store_.incarnation()
            && d.u64() == ref.generation && d.u64() == image.offset && d.u32() == page && d.u32() == ref.slot
            && d.u32() == length && d.pos == page_size - map_chunk,
        errc::corrupt,
        "wrong native map page identity"
    );
    require(
        std::ranges::all_of(bytes.subspan(d.pos + length), [](auto b) { return !b; }),
        errc::corrupt,
        "bad native map padding"
    );
    std::ranges::copy(bytes.subspan(d.pos, length), image.bytes.begin() + start);
}

void stripe_array::recover_map(decoder& root)
{
    const auto version = root.u32();
    require(version == 1 || version == 2, errc::unsupported, "unsupported native map directory");
    map_image image;
    image.pooled = version == 2;
    image.physical_zones = root.u32();
    image.offset = root.u64();
    image.membership = root.u64();
    const auto length = root.u32();
    const auto count = root.u32();
    const auto arena = map_region_size(image.physical_zones);
    const auto capacity = store_.auxiliary_size();
    require(
        length && count == (std::uint64_t{length} + map_chunk - 1) / map_chunk && count <= arena / pair_bytes
            && image.membership <= store_.membership_epoch() && image.offset % journal_alignment == 0
            && arena <= capacity && image.offset <= capacity - arena,
        errc::corrupt,
        "invalid native map geometry"
    );
    image.directory.reserve(count);
    std::vector<std::uint32_t> slots;
    slots.reserve(count);
    std::vector<bool> used(arena / page_size);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        map_reference ref{root.u64(), root.u32(), root.u32()};
        require(
            ref.generation && ref.generation <= store_.sequence() && ref.slot < used.size() && !used[ref.slot]
                && (image.pooled || ref.slot / 2 == i),
            errc::corrupt,
            "invalid native map page reference"
        );
        used[ref.slot] = true;
        image.directory.push_back(ref);
        slots.push_back(ref.slot);
    }
    require(
        root.bytes.size() - root.pos <= checkpoint_store::max_payload_suffix,
        errc::corrupt,
        "oversized enrollment suffix"
    );
    // read_pages coalesces physical neighbours. The authenticated
    // page number and retry destination remain in directory order.
    std::vector<std::uint32_t> order(count);
    std::iota(order.begin(), order.end(), 0U);
    std::ranges::sort(order, {}, [&](auto i) { return image.directory[i].slot; });
    for (std::size_t i = 0; i < count; ++i)
    {
        slots[i] = image.directory[order[i]].slot;
    }
    image.bytes.resize(length);
    // Never use the inactive slot as a substitute generation. Retry a
    // failed run one page at a time, including its original member.
    const auto members = store_.config().members;

    struct retry
    {
        std::uint32_t page, initial, attempt;
    };

    std::vector<retry> failed;
    store_.read_pages(
        image.offset,
        slots,
        [&](std::size_t index, std::uint32_t initial, std::span<const std::uint8_t> bytes)
        {
            const auto page = order[index];
            try
            {
                decode_map_page(image, page, bytes);
            }
            catch (const error&)
            {
                failed.push_back({page, initial, bytes.empty() ? 0U : 1U});
            }
        }
    );
    for (auto [page, initial, attempt] : failed)
    {
        for (; attempt < members; ++attempt)
        {
            try
            {
                const auto copy = store_.read_auxiliary(
                    (initial + attempt) % members,
                    page_offset(image.offset, image.directory[page].slot),
                    page_size
                );
                decode_map_page(image, page, copy);
                break;
            }
            catch (const error&)
            {
                // An unreadable or misdirected page cannot witness this root.
                continue;
            }
        }
        require(attempt < members, errc::unavailable, "no valid replica for native map page");
    }
    durable_map_ = std::move(image);
}

void stripe_array::scrub_map_pages() const
{
    for (std::uint32_t page = 0; page < durable_map_.directory.size(); ++page)
    {
        const auto& ref = durable_map_.directory[page];
        const auto offset = page_offset(durable_map_.offset, ref.slot);
        const auto expected = map_page(durable_map_, page);
        require(crc32c(expected) == ref.checksum, errc::corrupt, "bad durable map image");
        for (std::uint32_t member = 0; member < store_.config().members; ++member)
        {
            require(
                store_.read_auxiliary(member, offset, page_size) == expected,
                errc::corrupt,
                "bad native map replica"
            );
        }
    }
}

void stripe_array::repair_map_pages(std::uint32_t member)
{
    for (std::uint32_t page = 0; page < durable_map_.directory.size(); ++page)
    {
        const auto& ref = durable_map_.directory[page];
        const auto offset = page_offset(durable_map_.offset, ref.slot);
        const auto expected = map_page(durable_map_, page);
        require(crc32c(expected) == ref.checksum, errc::corrupt, "bad durable map image");
        auto matches = [&](auto index)
        {
            return try_or_none(
                       [&] { return store_.read_auxiliary(index, offset, page_size) == expected; }
            ).value_or(false);
        };
        if (matches(member))
        {
            continue;
        }
        bool valid = false;
        for (std::uint32_t source = 0; source < store_.config().members; ++source)
        {
            if (source != member && matches(source))
            {
                valid = true;
                break;
            }
        }
        require(valid, errc::unavailable, "no valid source for native map repair");
        store_.write_auxiliary_member(member, offset, expected);
        require(matches(member), errc::corrupt, "rebuilt native map replica failed readback");
    }
}
} // namespace tau::shora
