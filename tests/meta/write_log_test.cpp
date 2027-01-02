// RFC 0047 stage 1. These small rings force the first lap to overlap
// released bytes while the next group is still in flight.
#include <tau/shora/meta/write_log.hpp>
#include "../../src/meta/write_log_checksum.hpp"
#include "../../src/meta/write_log_hash.hpp"
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
namespace wl = write_log;
constexpr auto block = wl::block_bytes;
constexpr auto image_bytes = 8 * block;

wl::binding binding_for(std::uint32_t legs)
{
    return {
        .array = {1},
        .filesystem = {2},
        .log_set = {3},
        .epoch = {4},
        .geometry = {5},
        .volume = "vol",
        .segments = 2,
        .segment_bytes = 3 * block,
        .legs = legs,
        .roster = {wl::member{{6}, "disk-0"}, wl::member{{7}, "disk-1"}}
    };
}

wl::devices devices(const test_rig& rig)
{
    return {rig.devices[0], rig.devices.size() == 2 ? rig.devices[1] : nullptr};
}

test_rig blank(std::uint32_t legs)
{
    return test_rig({raid_layout::mirror, legs}, image_bytes);
}

wl::anchor small(wl::writer& log, std::string_view text)
{
    wl::item value{wl::item_type::metadata, {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}};
    return log.append(wl::operation::create, {&value, 1});
}

wl::anchor page(wl::writer& log, std::uint64_t lsn)
{
    byte_buffer name{'b', 'a', 'r'};
    byte_buffer data(block, 0x5a);
    const std::array values{
        wl::item{wl::item_type::metadata, name},
        wl::item{wl::item_type::page, data, 7, block, lsn, 19}
    };
    return log.append(wl::operation::write, values);
}

std::string image_hash(const byte_buffer& image)
{
    std::string result;
    for (auto byte : wl::format_v5::sha256({image}))
    {
        result += "0123456789abcdef"[byte >> 4];
        result += "0123456789abcdef"[byte & 15];
    }
    return result;
}

void golden_images(std::uint32_t legs)
{
    // write_log_vectors.py hashes complete images, including unused bytes,
    // for genesis, a two-frame group with PAD, and a mid-segment release.
    constexpr const char* golden[] = {
        "0721fd7c7541b2f6a4138903e60c7e2a8df2cb92ae2407f407aa6fc2f3aa56ab",
        "8f08ac0b9a154190ff259deec2490b90b25bb96f0977dfdbb09bf760850d9585",
        "23adcf995e03c74845c8bb99878378ab999996f63efd2fd3d0bc7212192f34b9",
        "3ea1ac96c636f1d6fc743d223ba87c4f493f17e36d6065e3573a23ed451b8c8e",
        "0c3dbaa01225ba7974264d2e7dcdc076d5d4495f4d7c060ac3dbc01af8707079",
        "1f68935fdeee7920cbb8bcbb6a8b2fb1f7246b57c1bae2bd49ed3cc13f94e920",
        "3fea50efda42b2be1bf49625c987ec3de8124534157c6f20c082cb49986a30a8",
        "49d9fbe81176c637057f8c5314ba16b02039bf5bfce735a805e28530b86c4492",
        "17f96278d1ad19869371405a99ef516be49d200bf72b34433f8c5bc9826bcd57"
    };
    auto config = binding_for(legs);
    auto rig = blank(legs);
    auto media = devices(rig);
    auto index = legs == 1 ? 0 : 3;
    auto compare = [&]
    {
        for (const auto& image : rig.media)
        {
            check(image_hash(image->bytes) == golden[index++], "golden write log image");
        }
    };
    rejects([&] { wl::writer log(config, media); });
    check(rig.scheduler->events == 0, "opening empty media never writes");
    wl::format(config, media);
    compare();
    rejects([&] { wl::format(config, media); });
    wl::anchor zero;
    wl::anchor one;
    wl::anchor two;
    {
        wl::writer log(config, media);
        rejects([&] { wl::writer second(config, media); });
        zero = log.durable().committed;
        auto before = rig.scheduler->events;
        one = small(log, "foo");
        two = page(log, 2);
        rejects([&] { small(log, "full"); });
        rejects([&] { log.release(one); });
        check(rig.scheduler->events == before && log.durable().committed == zero, "RAM admission only");
        check(log.commit() == two, "one commit covers both frames after clean refusal");
        compare();
        before = rig.scheduler->events;
        check(log.commit() == two && rig.scheduler->events == before, "covered cut costs no IO");
    }
    auto before = rig.scheduler->events;
    std::size_t replayed = 0;
    auto report = wl::inspect(
        config,
        media,
        wl::recovery_points{one, two},
        [&](const wl::anchor& point, wl::operation op, std::span<const wl::item> items)
        {
            ++replayed;
            check(point == two && op == wl::operation::write && items.size() == 2, "replay skips applied prefix");
            check(
                items[0].type == wl::item_type::metadata
                    && std::ranges::equal(items[0].bytes, byte_buffer{'b', 'a', 'r'}),
                "metadata item round trip"
            );
            const auto& p = items[1];
            check(
                p.type == wl::item_type::page && p.inode == 7 && p.offset == block && p.user_lsn == 2
                    && p.dirty_since == 19 && std::ranges::equal(p.bytes, byte_buffer(block, 0x5a)),
                "page item round trip"
            );
        }
    );
    check(report.selected.generation == 2 && replayed == 1 && rig.scheduler->events == before, "offline inspection");
    {
        wl::writer log(config, media);
        log.release(one);
        compare();
        rejects([&] { small(log, "still full"); });
    }
    rejects([&] { wl::inspect(config, media, wl::recovery_points{zero, two}); });
    auto wrong = two;
    wrong.chain[0] ^= 1;
    rejects([&] { wl::inspect(config, media, wl::recovery_points{one, wrong}); });
    wrong = one;
    wrong.end += block;
    rejects([&] { wl::inspect(config, media, wl::recovery_points{wrong, two}); });
    rejects([&] { wl::inspect(config, media, wl::recovery_points{two, one}); });
    {
        wl::writer log(config, media);
        rejects([&] { log.release(wrong); });
    }
    check(wl::inspect(config, media).selected.floor == one, "refused release keeps the old floor");
    for (unsigned lap = 0; lap < 24; ++lap)
    {
        wl::writer log(config, media);
        log.release(two);
        for (unsigned i = 0; i < 4; ++i)
        {
            auto previous = two;
            two = small(log, "next");
            check(two.lsn == previous.lsn + 1 && two.end > previous.end, "absolute LSN and end across laps");
        }
        rejects([&] { small(log, "too far"); });
        check(log.commit() == two, "commit a full lap");
    }
    check(wl::inspect(config, media).selected.committed == two, "repeated wrap recovery");
}

void limits()
{
    auto config = binding_for(1);
    auto rig = blank(1);
    auto media = devices(rig);
    auto bad = config;
    bad.segments = UINT64_MAX;
    rejects([&] { wl::format(bad, media); });
    bad.segments = 3;
    rejects([&] { wl::format(bad, media); });
    bad.segment_bytes = 4097;
    rejects([&] { wl::format(bad, media); });
    bad.segment_bytes = wl::max_segment_bytes + block;
    rejects([&] { wl::format(bad, media); });
    wl::format(config, media);
    wl::writer log(config, media);
    auto first = small(log, "a");
    rejects([&] { small(log, ""); });
    rejects([&] { small(log, std::string(2 * block, 'x')); });
    rejects([&] { page(log, 3); });
    byte_buffer data(block, 7);
    std::array values{wl::item{wl::item_type::page, data, 7, 1, 2, 19}};
    rejects([&] { log.append(wl::operation::write, values); });
    values[0].offset = 0;
    rejects([&] { log.append(static_cast<wl::operation>(0), values); });
    rejects([&] { log.append(wl::operation::mkdir, values); });
    values[0].bytes = std::span(data).first(block - 1);
    rejects([&] { log.append(wl::operation::write, values); });
    rejects([&] { log.append(wl::operation::write, {}); });
    std::vector<wl::item> too_many(wl::max_items + 1, wl::item{wl::item_type::metadata, data});
    rejects([&] { log.append(wl::operation::write, too_many); });
    check(log.commit() == first, "bad admissions do not consume LSN or lose pending group");

    config.segments = 3;
    config.segment_bytes = wl::max_segment_bytes;
    test_rig large({raid_layout::stripe, 1}, 2 * block + config.segments * config.segment_bytes);
    wl::format(config, devices(large));
    wl::writer bounded(config, devices(large));
    std::string big(config.segment_bytes - 2 * block, 'x');
    small(bounded, big);
    auto second = small(bounded, big);
    rejects([&] { small(bounded, "commit first"); });
    check(bounded.commit() == second && small(bounded, "retry").lsn == 3, "bounded group reserves wrap bytes");
}

void file_restart()
{
    temp_directory dir;
    auto path = (dir.path / "log").string();
    auto config = binding_for(1);
    wl::anchor point;
    {
        wl::devices media{file_device::create(path, image_bytes)};
        config.roster[0].identity = media[0]->identity();
        wl::format(config, media);
        wl::writer log(config, media);
        point = small(log, "file");
        log.commit();
    }
    {
        wl::devices media{file_device::open(path)};
        check(wl::inspect(config, media).selected.committed == point, "read-only file restart");
        rejects([&] { wl::writer log(config, media); });
    }
    wl::writer log(config, {file_device::open(path, true)});
    check(log.durable().committed == point, "writable file restart");
}

void store_u32(std::span<std::uint8_t> target, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        target[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

void reseal(std::span<std::uint8_t> bytes)
{
    store_u32(bytes.last(4), 0);
    store_u32(bytes.last(4), crc32c(bytes));
}

void damage_fields()
{
    auto config = binding_for(1);
    auto rig = blank(1);
    auto media = devices(rig);
    wl::format(config, media);
    wl::anchor first;
    wl::anchor second;
    {
        wl::writer log(config, media);
        first = small(log, "foo");
        second = page(log, 2);
        log.commit();
    }
    auto& image = rig.media[0]->bytes;
    const auto good = image;
    auto previous_head = std::span(image).first(block);
    store_u32(previous_head.subspan(8), 3);
    reseal(previous_head);
    try
    {
        wl::writer log(config, media);
        check(false, "version 3 accepted");
    }
    catch (const error& e)
    {
        check(e.code == errc::unsupported, "old log beside valid head");
    }
    image = good;
    auto refused = [&]
    {
        std::size_t seen = 0;
        rejects([&] { wl::inspect(config, media, {}, [&](auto&, auto, auto) { ++seen; }); });
        check(seen == 0, "never offer a shorter replay on a bad suffix");
        image = good;
    };
    // Common head fields, both anchors, reserved space, copy and device
    // identity. A valid CRC must not hide a second incompatible head.
    for (auto offset : {0,    8,    12,   16,   32,   48,   64,   80,   112,  120,  124,  128,  132, 135,
                        3584, 3592, 3624, 3632, 3640, 3672, 3680, 3688, 3720, 3752, 4068, 4072, 4076})
    {
        image[offset] ^= 1;
        reseal(std::span(image).first(block));
        refused();
    }
    image[block - 1] ^= 1;
    auto report = wl::inspect(config, media);
    check(report.generations[0][0] == 0 && report.selected.committed == second, "torn head with good sibling");
    image[2 * block - 1] ^= 1;
    refused();

    for (auto offset : {0, 8, 24, 32, 40, 48, 80, 4092})
    {
        image[2 * block + offset] ^= 1;
        refused();
    }
    for (auto offset : {0, 8, 12, 4092})
    {
        image[4 * block + offset] ^= 1;
        refused();
    }
    // Header, each item field including page identity and CRC, padding,
    // repeated length and LSN, end magic and chain digest.
    for (auto offset : {0,   8,   12,  16,  20,  36,  44,  52,  60,  92,   96,   100,  104,  124,  128,  132,
                        136, 139, 143, 147, 155, 163, 171, 179, 183, 4278, 4279, 8136, 8140, 8144, 8152, 8160})
    {
        image[6 * block + offset] ^= 1;
        refused();
    }
    // Even after a page CRC is repaired the committed chain must
    // bind both kinds of data and the logical page identity.
    for (auto offset : {136, 147, 183})
    {
        auto frame = std::span(image).subspan(6 * block);
        frame[offset] ^= 1;
        store_u32(frame.subspan(179), crc32c(frame.subspan(183, block)));
        refused();
    }
    // Recompute the enclosing checksums so that only the semantic checks
    // can catch a malformed length, item, page, reserved byte or trailer.
    for (auto offset :
         {12, 16, 36, 44, 52, 60, 92, 96, 100, 104, 128, 132, 139, 143, 155, 163, 179, 183, 4279, 8140, 8144, 8152})
    {
        auto frame = std::span(image).subspan(6 * block);
        frame[offset] ^= 0x80;
        reseal(frame.first(128));
        std::array<std::uint8_t, 4> metadata_sum{};
        store_u32(metadata_sum, crc32c(frame.subspan(136, 3)));
        auto chain = wl::format_v5::checksum({frame.first(136), metadata_sum, frame.subspan(139, 44)});
        std::ranges::copy(chain, frame.last(32).begin());
        for (unsigned copy = 0; copy < 2; ++copy)
        {
            auto head = std::span(image).subspan(copy * block, block);
            std::ranges::copy(chain, head.subspan(3640).begin());
            reseal(head);
        }
        refused();
    }
    // Ignore a complete but uncommitted suffix. Conversely, a valid A
    // pointing at missing bytes cannot be discarded in favour of B.
    auto old = blank(1);
    wl::format(config, devices(old));
    {
        wl::writer log(config, devices(old));
        small(log, "foo");
        log.commit();
    }
    std::copy_n(old.media[0]->bytes.begin(), 2 * block, image.begin());
    check(wl::inspect(config, media).selected.committed == first, "no speculative tail scan");
    // Make adjacent generations with a common predecessor.
    {
        wl::writer log(config, media);
        page(log, 2);
        log.commit();
    }
    std::copy_n(old.media[0]->bytes.begin() + block, block, image.begin() + block);
    check(wl::inspect(config, media).selected.committed == second, "adopt higher complete A");
    image.back() ^= 1;
    refused();
    {
        wl::writer log(config, media);
        log.release(first);
    }
    image[2 * block + 40] ^= 1;
    reseal(std::span(image).subspan(2 * block, block));
    rejects([&] { wl::inspect(config, media); });
}

void history()
{
    auto config = binding_for(2);
    auto rig = blank(2);
    auto media = devices(rig);
    wl::format(config, media);
    auto initial = rig;
    wl::anchor first;
    wl::anchor second;
    {
        wl::writer log(config, media);
        first = small(log, "one");
        log.commit();
    }
    auto old = rig;
    auto other = rig;
    {
        wl::writer log(config, devices(other));
        small(log, "fork");
        log.commit();
    }
    {
        wl::writer log(config, media);
        second = small(log, "two");
        log.commit();
    }
    auto refused = [&](const wl::devices& attempt)
    {
        auto before = rig.scheduler->events;
        rejects([&] { wl::inspect(config, attempt); });
        rejects([&] { wl::writer log(config, attempt); });
        check(rig.scheduler->events == before, "conflict discovery is read only");
    };
    refused({media[1], media[0]});
    refused({media[0], {}});
    refused({media[0], media[0]});
    refused({media[0], other.devices[1]});
    refused({media[0], initial.devices[1]});
    refused({old.devices[0], media[1]});
    refused({media[0], old.devices[1]});
    rejects([&] { wl::inspect_survivor(config, 1, old.devices[1], wl::recovery_points{first, second}); });
    auto wrong = config;
    wrong.epoch[0]++;
    rejects([&] { wl::inspect(wrong, media); });
    wrong = config;
    wrong.roster[1].id[0]++;
    rejects([&] { wl::inspect(wrong, media); });

    // A leg from before a release still has exactly the right body.
    // Its two complete old heads cannot be a publication cut.
    auto released = rig;
    {
        wl::writer log(config, devices(released));
        log.release(first);
    }
    refused({released.devices[0], media[1]});
    refused({media[0], released.devices[1]});

    auto& image = rig.media[1]->bytes;
    const auto good = image;
    {
        wl::writer log(config, media, {}, true);
        small(log, "pending");
        image = old.media[1]->bytes;
        auto before = rig.scheduler->events;
        rejects([&] { log.commit(); });
        rejects([&] { log.commit(); });
        check(rig.scheduler->events == before, "a leg returning old fences an active writer before reuse");
        image = good;
    }
    {
        wl::writer log(config, media);
        small(log, "pending");
        rig.media[1]->identity = "replacement";
        auto before = rig.scheduler->events;
        rejects([&] { log.commit(); });
        check(rig.scheduler->events == before, "identity change fences before the first write");
        rig.media[1]->identity = config.roster[1].identity;
        rejects([&] { log.commit(); });
    }
    // A complete old pair is impossible even when the newer body happens
    // to be present. Neither leg may be silently promoted over its peer.
    std::copy_n(old.media[1]->bytes.begin(), 2 * block, image.begin());
    refused(media);
    // Losing either newest copy while the other leg returns old must
    // never make the previous generation electable, even on a survivor.
    for (auto offset : {1U, 4097U})
    {
        rig.media[0]->bytes[offset] ^= 1;
        refused(media);
        check(wl::inspect_survivor(config, 0, media[0]).selected.committed == second, "surviving head is current");
        rig.media[0]->bytes[offset] ^= 1;
    }
    image = good;
    image[3 * block + 128] ^= 1;
    refused(media);
    check(wl::inspect_survivor(config, 0, media[0]).selected.committed == second, "verified read-only survivor");
    image = good;
    std::copy_n(initial.media[1]->bytes.begin() + block, block, image.begin() + block);
    refused(media);
    image = good;
    std::copy_n(old.media[1]->bytes.begin() + block, block, image.begin() + block);
    image[block + 3592] ^= 1;
    reseal(std::span(image).subspan(block, block));
    refused(media);
    image = good;
    {
        wl::writer log(config, media);
        log.release(second);
        for (int i = 0; i < 4; ++i)
        {
            small(log, "new");
        }
        log.commit();
    }
    const auto wrapped = image;
    for (auto offset : {2, 3, 4})
    {
        std::copy_n(good.begin() + offset * block, block, image.begin() + offset * block);
        refused(media);
        image = wrapped;
    }
}

class faulty_device final
    : public storage_device
    , public direct_access
{
public:
    std::shared_ptr<storage_device> device;
    mutable std::size_t reads = 0;
    std::uint64_t bad_read = UINT64_MAX;
    bool eio = false, short_write = false, short_head = false;
    bool independent = false;
    std::uint32_t unit = block;

    // Separate physical geometry from the direct I/O constraint. This
    // synchronous test adapter never submits through a descriptor.
    std::uint32_t physical_block_size() const override
    {
        return device->physical_block_size();
    }

    std::uint32_t alignment() const override
    {
        return unit;
    }

    int descriptor() const override
    {
        return -1;
    }

    std::uint32_t write_band(std::uint64_t) const override
    {
        return no_band;
    }

    std::uint64_t begin_read(std::uint64_t offset, std::size_t) const override
    {
        return offset;
    }

    std::uint64_t begin_write(std::uint64_t offset, std::size_t) override
    {
        return offset;
    }

    void end_write(std::uint64_t, bool) noexcept override
    {
    }

    std::uint64_t begin_flush() override
    {
        return 0;
    }

    void end_flush(std::uint64_t, bool) noexcept override
    {
    }

    void aligned(std::uint64_t offset, std::size_t length) const
    {
        require(offset % unit == 0 && length % unit == 0, errc::invalid, "unaligned log IO");
    }

    std::function<void(char)> before = [](char) {};

    bool independent_member_io() const override
    {
        return independent;
    }

    const std::string& identity() const override
    {
        return device->identity();
    }

    std::uint64_t size() const override
    {
        return device->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        aligned(offset, length);
        ++reads;
        if (offset <= bad_read && bad_read - offset < length)
        {
            require(!eio, errc::io, "injected log read EIO");
            length = bad_read - offset;
        }
        return device->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        aligned(offset, bytes.size());
        before('W');
        device->write(offset, short_write ? bytes.first(1) : bytes);
    }

    void flush() override
    {
        before('F');
        device->flush();
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        aligned(offset, bytes.size());
        before(offset >= 2 * block ? 'D' : offset >= block ? 'B' : 'A');
        device->write_fua(offset, short_head ? bytes.first(bytes.size() / 4) : bytes);
    }
};

void mixed_legs()
{
    auto config = binding_for(2);
    auto rig = blank(2);
    auto first = std::make_shared<faulty_device>();
    auto second = std::make_shared<faulty_device>();
    first->device = rig.devices[0];
    first->unit = wl::sector_bytes;
    second->device = rig.devices[1];
    const wl::devices media{first, second};
    config.alignment = wl::frame_alignment(media);
    check(config.alignment == block, "a 4 KiB leg sets the alignment for both");
    wl::format(config, media);
    wl::writer log(config, media);
    const auto point = page(log, 1);
    check(point.end == 3 * block, "misaligned mixed mirror");
    log.commit();
    check(wl::inspect_survivor(config, 0, first).selected.committed == point, "wrong survivor alignment");
}

// One 512-byte PAD between two mixed groups. Release through the
// preceding frame, then overwrite the same positions a lap later.
void compact_frames()
{
    auto config = binding_for(2);
    auto rig = blank(2);
    auto first = std::make_shared<faulty_device>();
    auto second = std::make_shared<faulty_device>();
    first->device = rig.devices[0];
    second->device = rig.devices[1];
    const wl::devices media{first, second};
    first->unit = wl::sector_bytes;
    config.alignment = wl::sector_bytes;
    rejects([&] { wl::format(config, media); });
    rejects([&] { wl::frame_alignment(media, wl::sector_bytes); });
    second->unit = wl::sector_bytes;
    check(wl::frame_alignment(media) == wl::sector_bytes, "missed the smaller transfer unit");
    wl::format(config, media);
    auto old = config;
    old.alignment = block;
    rejects([&] { wl::inspect(old, media); });

    constexpr std::size_t sector = wl::sector_bytes;
    constexpr auto length = block + sector;
    const auto segment = config.segment_bytes;
    wl::anchor start;
    wl::anchor last;
    for (std::uint64_t lap = 0; lap < 2; ++lap)
    {
        wl::writer log(config, media, {}, true);
        start = small(log, std::string(5 * sector, 'a'));
        const auto point = page(log, start.lsn + 1);
        check(point.end == start.end + length && point.end % segment == segment - sector, "wrong page charge");
        log.commit();
        log.release(point);
        const auto next = page(log, point.lsn + 1);
        check(next.end - point.end == sector + block + length, "missed one-sector PAD");
        last = small(log, std::string(6 * sector, 'b'));
        check(last.end == (lap + 1) * 2 * segment, "missed exact ring end");
        rejects([&] { small(log, "full"); });
        log.commit();
        unsigned seen = 0;
        wl::inspect(
            config,
            media,
            {},
            [&](const auto& anchor, auto op, auto items)
            {
                if (!seen++)
                {
                    check(anchor == next && op == wl::operation::write && items.size() == 2, "missing wrapped write");
                }
                else
                {
                    check(anchor == last && op == wl::operation::create && items.size() == 1, "missing metadata tail");
                }
            }
        );
        check(seen == 2, "short replay from PAD");
        log.release(last);
    }

    // Reuse the page address above. A complete head must never make
    // a short or stale suffix acceptable, even on the second leg.
    const auto offset = 3 * block + 6 * sector;
    const auto stale = first->read(offset, length);
    {
        wl::writer log(config, media);
        start = small(log, std::string(5 * sector, 'z'));
        last = page(log, start.lsn + 1);
        log.commit();
    }
    const auto good = first->read(offset, length);
    check(good.back() != stale.back(), "stale tail fixture needs a different last byte");
    auto target = std::span(rig.media[1]->bytes).subspan(offset, length);
    unsigned seen = 0;
    auto inspect = [&] { wl::inspect(config, media, {}, [&](auto&, auto, auto) { ++seen; }); };
    for (std::size_t n = 0; n < length; ++n)
    {
        second->bad_read = offset + n;
        rejects(inspect);
        second->bad_read = UINT64_MAX;
        std::ranges::copy(std::span(stale).subspan(n), target.subspan(n).begin());
        rejects(inspect);
        std::ranges::copy(good, target.begin());
    }
    check(!seen, "partial replay on a damaged mirror");
    inspect();
    check(seen == 2 && wl::inspect_survivor(config, 1, second).selected.committed == last, "short intact replay");

    // Each bank has independent prefixes and mutable sectors. Lose
    // any one of the sixteen sectors, including either newest copy.
    auto& bytes = rig.media[1]->bytes;
    for (std::size_t at = 0; at < 2 * block; at += sector)
    {
        auto cut = rig;
        cut.media[1]->bytes[at] ^= 1;
        check(wl::inspect_survivor(config, 1, cut.devices[1]).selected.committed == last, "lost newest sector");
        const wl::writer repaired(config, devices(cut));
        check(repaired.durable().committed == last && wl::inspect(config, devices(cut)).complete, "head repair");
    }

    // A checksum-valid old version is evidence even beside a good sibling.
    auto bank = std::span(bytes).first(block);
    store_u32(bank.subspan(8), 4);
    byte_buffer record(bank.begin(), bank.begin() + 3 * sector);
    record.insert(record.end(), bank.begin() + 6 * sector, bank.begin() + 7 * sector);
    reseal(record);
    std::ranges::copy(std::span(record).last(4), bank.begin() + 7 * sector - 4);
    try
    {
        inspect();
        check(false, "version 4 accepted");
    }
    catch (const error& e)
    {
        check(e.code == errc::unsupported, "missing log version diagnostic");
    }
}

void fenced(wl::writer& log)
{
    rejects([&] { log.commit(); });
    rejects([&] { log.release(log.durable().floor); });
    rejects([&] { small(log, "retry"); });
}

void parallel_io(bool split, bool stage = false)
{
    auto config = binding_for(2);
    for (unsigned bad : {0, 1})
    {
        for (auto failure : std::string_view(split ? "-WFAB" : "-DAB"))
        {
            auto rig = blank(2);
            std::array pair{std::make_shared<faulty_device>(), std::make_shared<faulty_device>()};
            wl::devices media{pair[0], pair[1]};
            for (unsigned leg : {0, 1})
            {
                pair[leg]->device = rig.devices[leg];
                pair[leg]->independent = true;
            }
            wl::format(config, media);
            {
                wl::writer log(config, media);
                small(log, "first");
                log.commit();
            }
            std::mutex mutex;
            std::condition_variable changed;
            std::array<std::string, 2> seen;
            {
                wl::writer log(config, media);
                for (unsigned leg : {0, 1})
                {
                    pair[leg]->reads = 0;
                    pair[leg]->before = [&, leg](char op)
                    {
                        // Rendezvous inside the adapter. A serial dispatch
                        // times out instead of hanging the test runner.
                        std::unique_lock lock(mutex);
                        seen[leg] += op;
                        auto n = seen[leg].size();
                        changed.notify_all();
                        if (failure == 'W' && n > 1)
                        {
                            return;
                        }
                        auto both =
                            changed.wait_for(lock, std::chrono::seconds(2), [&] { return seen[1 - leg].size() >= n; });
                        require(both, errc::io, "log mirror did not overlap");
                        require(leg != bad || op != failure, errc::io, "injected mirror failure");
                    };
                }
                // Force PAD, a segment header and a second frame on
                // the multi-range path, or a single small frame.
                small(log, std::string(split ? block : 6, 's'));
                auto publish = [&]
                {
                    if (stage)
                    {
                        log.stage_body();
                        check(seen[0] == "W" && seen[1] == "W", "one sealed range on both legs");
                        check(log.durable().committed.lsn == 1, "staged prefix must stay invisible");
                    }
                    log.commit();
                };
                if (failure == '-')
                {
                    publish();
                }
                else
                {
                    rejects(publish);
                    fenced(log);
                    check(log.durable().committed.lsn == 1, "failed mirror never acknowledges the group");
                }
                check(pair[0]->reads == 0 && pair[1]->reads == 0, "no mirror read-back by default");
            }
            // A body failure may let the other leg flush. A failed
            // phase always drains both workers before returning.
            for (unsigned leg : {0, 1})
            {
                const auto* expected = failure == 'W' && (stage || leg == bad) ? "W"
                                       : failure == 'W' || failure == 'F'      ? "WWWF"
                                       : failure == 'D'                        ? "D"
                                       : failure == 'A'                        ? (split ? "WWWFA" : "DA")
                                                                               : (split ? "WWWFAB" : "DAB");
                check(seen[leg] == expected, "failed mirror drains before the next publication phase");
                pair[leg]->before = [](char) {};
            }
            rig.restart();
            auto selected = wl::inspect(config, devices(rig)).selected;
            auto published = failure != 'D' && failure != 'W' && failure != 'F';
            check(selected.committed.lsn == (published ? 2U : 1U), "only a complete mirrored body can be published");
            wl::writer recovered(config, devices(rig));
            check(recovered.durable() == selected, "repair either completion order");
        }
    }
}

void mirror_reuse()
{
    auto config = binding_for(2);
    auto rig = blank(2);
    auto second = std::make_shared<faulty_device>();
    second->device = rig.devices[1];
    auto first = std::make_shared<faulty_device>();
    first->device = rig.devices[0];
    first->independent = true;
    wl::devices media{first, second};
    wl::format(config, media);
    auto caller = std::this_thread::get_id();
    second->before = [&](char)
    { require(std::this_thread::get_id() == caller, errc::io, "parallel dispatch to a serial device"); };
    {
        wl::writer log(config, media);
        small(log, "one");
        log.commit();
    }
    second->before = [](char) {};
    second->independent = true;
    wl::anchor last;
    {
        wl::writer log(config, media);
        for (unsigned i = 0; i < 128; ++i)
        {
            log.release(log.durable().committed);
            last = small(log, "again");
            log.commit();
        }
    }
    check(wl::inspect(config, media).selected.committed == last, "mirror worker preserves both histories across laps");
}

void release_index()
{
    auto config = binding_for(1);
    auto rig = blank(1);
    auto counted = std::make_shared<faulty_device>();
    counted->device = rig.devices[0];
    wl::devices media{counted};
    wl::format(config, media);
    wl::anchor first;
    wl::anchor second;
    wl::anchor third;
    {
        wl::writer log(config, media);
        counted->reads = 0;
        first = small(log, "one");
        second = small(log, "two");
        log.commit();
        third = small(log, "three");
        log.commit();
        check(counted->reads == 0, "ordinary commits never read");
        auto wrong = first;
        wrong.chain.back() ^= 1;
        rejects([&] { log.release(wrong); });
        log.release(first);
        check(counted->reads == 0, "release checks the complete anchor in RAM");
    }
    {
        wl::writer log(config, media);
        counted->reads = 0;
        log.release(second);
        check(log.durable().floor_header == wl::digest{}, "release to segment boundary clears header");
        log.release(third);
        auto fourth = small(log, "four");
        log.commit();
        log.release(fourth);
        check(counted->reads == 0, "restart rebuilds retained anchors through a partial segment");
    }
    check(wl::inspect(config, media).selected.floor.lsn == 4, "released through the rebuilt index");
}

void short_io()
{
    auto config = binding_for(1);
    auto rig = blank(1);
    auto faulty = std::make_shared<faulty_device>();
    faulty->device = rig.devices[0];
    wl::devices media{faulty};
    wl::format(config, media);
    wl::anchor first;
    {
        wl::writer log(config, media);
        small(log, "previous");
        first = small(log, "one");
        log.commit();
    }
    faulty->reads = 0;
    check(
        wl::inspect(config, media).selected.committed == first && faulty->reads == 3,
        "two heads and one protected segment read"
    );
    for (bool eio : {false, true})
    {
        faulty->eio = eio;
        for (auto offset : {0, 1, 2, 3, 4})
        {
            faulty->bad_read = offset * block;
            rejects([&] { wl::writer log(config, media); });
            rejects([&] { wl::inspect(config, media); });
        }
    }
    faulty->bad_read = UINT64_MAX;
    for (bool head : {false, true})
    {
        wl::writer log(config, media, {}, true);
        faulty->short_head = head;
        faulty->short_write = !head;
        small(log, "two");
        rejects([&] { log.commit(); });
        fenced(log);
        check(log.durable().committed == first, "short write cannot advance D");
    }
    check(wl::inspect(config, media).selected.committed == first, "short IO preserves earlier group");
}

// Model each successful barrier independently of the media. The last
// body group in the first lap ends at the physical end of the ring.
struct cut_point
{
    unsigned committed, floor;
};

constexpr cut_point cuts[] = {{1, 0}, {2, 0}, {2, 2}, {4, 2}, {4, 3}, {5, 3}, {5, 4}};

void exercise(test_rig& rig, unsigned& ack)
{
    wl::writer log(binding_for(rig.media.size()), devices(rig));
    try
    {
        auto two = page(log, 2);
        log.stage_body();
        log.commit();
        ++ack;
        log.release(two);
        ++ack;
        auto three = small(log, "three");
        log.stage_body();
        auto four = small(log, "four");
        log.stage_body();
        log.commit();
        ++ack;
        log.release(three);
        ++ack;
        page(log, 5);
        log.stage_body();
        log.commit();
        ++ack;
        log.release(four);
        ++ack;
    }
    catch (const error&)
    {
        fenced(log);
        throw;
    }
}

wl::head check_prefix(test_rig& rig, unsigned ack, std::optional<std::uint32_t> survivor = {})
{
    auto config = binding_for(rig.media.size());
    auto media = devices(rig);
    std::vector<std::uint64_t> seen;
    auto replay = [&](const wl::anchor& point, wl::operation op, std::span<const wl::item> items)
    {
        auto lsn = point.lsn;
        seen.push_back(lsn);
        if (lsn == 2 || lsn == 5)
        {
            check(
                op == wl::operation::write && items.size() == 2 && items[1].user_lsn == lsn
                    && std::ranges::equal(items[0].bytes, byte_buffer{'b', 'a', 'r'})
                    && std::ranges::equal(items[1].bytes, byte_buffer(block, 0x5a)),
                "whole page transaction after cut"
            );
        }
        else
        {
            std::string_view text = lsn == 1 ? "one" : lsn == 3 ? "three" : "four";
            check(
                op == wl::operation::create && items.size() == 1 && std::ranges::equal(items[0].bytes, text),
                "metadata transaction after cut"
            );
        }
    };
    auto before = rig.scheduler->events;
    auto report = survivor ? wl::inspect_survivor(config, *survivor, media[*survivor], {}, replay)
                           : wl::inspect(config, media, {}, replay);
    auto head = report.selected;
    check(rig.scheduler->events == before, "inspection never repairs");
    check(
        head.generation >= 2 + ack && head.generation <= 3 + ack && head.generation - 2 < std::size(cuts),
        "acknowledged cut or whole in-flight group"
    );
    auto expected = cuts[head.generation - 2];
    check(
        head.committed.lsn == expected.committed && head.floor.lsn == expected.floor,
        "cut preserves exact commit and release boundaries"
    );
    check(seen.size() == expected.committed - expected.floor, "no missing or extra replay");
    for (std::size_t i = 0; i < seen.size(); ++i)
    {
        check(seen[i] == expected.floor + i + 1, "each protected LSN once in order");
    }
    return head;
}

void reopen(test_rig& rig, unsigned ack, unsigned repair_generation = 0)
{
    auto config = binding_for(rig.media.size());
    auto selected = check_prefix(rig, ack);
    if (config.legs == 2)
    {
        auto left = check_prefix(rig, ack, 0);
        auto right = check_prefix(rig, ack, 1);
        check(selected.generation == std::max(left.generation, right.generation), "adopt highest verified generation");
    }
    if (repair_generation)
    {
        check(selected.generation == repair_generation, "recovery cut never rolls back a certified group");
    }
    {
        wl::writer log(config, devices(rig));
        check(log.durable() == selected, "writable restart agrees with inspector");
    }
    rig.restart();
    auto again = wl::inspect(config, devices(rig));
    check(again.selected == selected, "second cold open after repair");
    for (std::size_t i = 0; i < config.legs; ++i)
    {
        check(
            again.generations[i][0] == selected.generation && again.generations[i][1] == selected.generation,
            "both copies current on every leg"
        );
    }
}

enum class scenario
{
    format,
    groups,
    repair
};

void run_scenario(test_rig& rig, scenario test, unsigned& ack)
{
    auto config = binding_for(rig.media.size());
    switch (test)
    {
        case scenario::format:
            wl::format(config, devices(rig));
            break;
        case scenario::groups:
            exercise(rig, ack);
            break;
        case scenario::repair:
        {
            wl::writer log(config, devices(rig));
            break;
        }
    }
}

void cut_matrix(const test_rig& stable, scenario test, unsigned prior = 0, unsigned repair_generation = 0)
{
    auto config = binding_for(stable.media.size());
    test_rig clean(stable);
    unsigned completed = prior;
    run_scenario(clean, test, completed);
    auto events = clean.scheduler->events;
    const auto trace = clean.scheduler->trace;
    check(events > 0, "nonempty log fault exercise");
    if (test == scenario::groups)
    {
        check(completed + 1 == std::size(cuts), "model covers every successful group");
        reopen(clean, completed);
    }
    if (test == scenario::repair)
    {
        reopen(clean, completed, repair_generation);
    }
    for (std::size_t site = 0; site < events; ++site)
    {
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (auto tear : {1024U, 1U, 140U, 512U, 4095U, 4096U, 8160U})
            {
                if (fault != fault_kind::torn && tear != 1024)
                {
                    continue;
                }
                test_rig live(stable);
                live.scheduler->plan = fault_plan{site, fault, tear};
                unsigned ack = prior;
                bool fired = false;
                try
                {
                    run_scenario(live, test, ack);
                }
                catch (const power_cut_event&)
                {
                    fired = fault != fault_kind::io_error;
                }
                catch (const error& e)
                {
                    fired = fault == fault_kind::io_error && e.code == errc::io;
                }
                check(
                    fired && live.scheduler->events == site + 1 && live.scheduler->trace.back() == trace[site],
                    "log fault fired at requested operation and stopped IO"
                );
                for (auto policy :
                     {power_cut_policy::drop_all,
                      power_cut_policy::persist_all,
                      power_cut_policy::prefix,
                      power_cut_policy::random_subset})
                {
                    auto seed = 0x47'0000ULL + site * 8192 + tear;
                    auto cold = live.fork(policy, seed);
                    if (test == scenario::format)
                    {
                        // There is no previously acknowledged head during
                        // format. Every leg needs at least its complete A.
                        bool ready = true;
                        for (std::size_t i = 0; i < config.legs; ++i)
                        {
                            ready &= std::equal(
                                cold.media[i]->bytes.begin(),
                                cold.media[i]->bytes.begin() + block,
                                clean.media[i]->bytes.begin()
                            );
                        }
                        if (!ready)
                        {
                            rejects([&] { wl::inspect(config, devices(cold)); });
                        }
                        else
                        {
                            wl::writer opened(config, devices(cold));
                            check(
                                opened.durable().generation == 1 && !opened.durable().committed.lsn,
                                "interrupted format yields only genesis"
                            );
                        }
                    }
                    else
                    {
                        reopen(cold, ack, repair_generation);
                    }
                }
            }
        }
    }
}

// Cross a physical wrap with either a single range FUA or an early
// segment header and a growing tail. Model sector arrival order before
// the body fence, then both head phases of the append and the floor.
void sector_cuts(unsigned legs, bool staged)
{
    constexpr std::size_t sector = wl::sector_bytes;
    auto config = binding_for(legs);
    config.alignment = sector;
    auto rig = blank(legs);
    wl::format(config, devices(rig));
    wl::writer log(config, devices(rig));
    for (unsigned segment = 0; segment < 2; ++segment)
    {
        small(log, "one");
        page(log, 3 * segment + 2);
        const auto end = small(log, std::string(5 * sector, 'a'));
        check(end.end == (segment + 1ULL) * config.segment_bytes, "short first lap");
        log.commit();
        log.release(end);
    }
    small(log, "wrapped");
    const auto prior = staged ? log.durable().committed : log.commit();
    const test_rig before(rig);
    const auto start = rig.scheduler->events;
    if (staged)
    {
        log.stage_body();
        check(rig.scheduler->events == start + legs, "stage only the wrapped header");
    }
    const byte_buffer metadata{'n'};
    const wl::prepared_page image(byte_buffer(block, 0xa7), 7, block);
    const std::array items{
        wl::item{wl::item_type::metadata, metadata},
        wl::item{wl::item_type::page, *image.bytes, 7, block, prior.lsn + 1, 19, 0, 0, &image}
    };
    const auto end = log.append(wl::operation::write, items);
    log.commit();
    check(rig.scheduler->events == start + (staged ? 4ULL : 2ULL) * legs, "unexpected body or head IO");
    const test_rig committed(rig);
    log.release(end);

    auto recover = [&](test_rig& cut, const wl::anchor& minimum)
    {
        const auto result = wl::inspect(config, devices(cut)).selected;
        check(result.committed == minimum || result.committed == end, "rollback or partial group");
        check(result.floor == log.durable().floor || result.floor.lsn == 6, "partial floor");
        check(result.floor.lsn <= result.committed.lsn, "floor overtook commit");
        for (unsigned leg = 0; legs == 2 && leg < legs; ++leg)
        {
            const auto survivor = wl::inspect_survivor(config, leg, cut.devices[leg]).selected.committed;
            check(survivor == minimum || survivor == end, "survivor lost prefix");
        }
        wl::writer restart(config, devices(cut));
        check(restart.durable() == result, "repair changed elected head");
    };

    if (legs == 2)
    {
        // An entire lagging leg, including the old body, cannot be
        // treated like an interrupted head write on a current mirror.
        auto stale = committed;
        stale.media[1]->bytes = before.media[1]->bytes;
        rejects([&] { wl::inspect(config, devices(stale)); });
        auto fork = before;
        {
            wl::writer other(config, devices(fork));
            small(other, "different edit");
            other.commit();
        }
        fork.media[0]->bytes = committed.media[0]->bytes;
        rejects([&] { wl::inspect(config, devices(fork)); });
    }

    const auto body = 3 * block + sector;
    // Every prefix of every sector order is a subset. For a single
    // range choose the nine bits independently on each leg. For the
    // staged case vary all eighteen bits (including header and metadata)
    // on one leg, with reversed arrival order on the other.
    const unsigned sectors = staged ? 18 : 9;
    const auto first = staged ? 2 * block : body;
    for (unsigned mask = 0; mask < (1U << (staged ? sectors : legs * sectors)); ++mask)
    {
        auto cut = before;
        for (unsigned leg = 0; leg < legs; ++leg)
        {
            for (unsigned i = 0; i < sectors; ++i)
            {
                const auto bit = staged ? i : leg * sectors + i;
                if ((mask >> bit) & 1U)
                {
                    const auto at = first + sector * (leg ? sectors - 1 - i : i);
                    std::copy_n(committed.media[leg]->bytes.begin() + at, sector, cut.media[leg]->bytes.begin() + at);
                }
            }
        }
        check(wl::inspect(config, devices(cut)).selected.committed == prior, "body alone published a commit");
    }
    // A lost sector under a valid new head is damage, never a reason
    // to silently pick an older acknowledged prefix.
    for (unsigned leg = 0; leg < legs; ++leg)
    {
        for (unsigned i = 0; i < 9; ++i)
        {
            auto lost = committed;
            const auto at = body + sector * i;
            std::copy_n(before.media[leg]->bytes.begin() + at, sector, lost.media[leg]->bytes.begin() + at);
            rejects([&] { wl::inspect(config, devices(lost)); });
        }
    }
    // All subsets of the two new sectors per leg, with an independent
    // prefix tear in either sector. A release has a second ordered pair.
    for (const bool floor : {false, true})
    {
        const auto& old = floor ? committed : before;
        const auto& next = floor ? rig : committed;
        const auto generation = wl::inspect(config, devices(next)).selected.generation;
        for (unsigned phase = 0; phase <= static_cast<unsigned>(floor); ++phase)
        {
            const auto bank = (generation % 2) ^ phase;
            for (unsigned mask = 0; mask < (1U << (2 * legs)); ++mask)
            {
                for (auto tear : {0U, 1U, 17U, 139U, 511U})
                {
                    auto cut = next;
                    for (unsigned leg = 0; leg < legs; ++leg)
                    {
                        auto& data = cut.media[leg]->bytes;
                        const auto& previous = old.media[leg]->bytes;
                        if (!phase)
                        {
                            const auto at = (1 - bank) * block;
                            std::ranges::copy(
                                std::span(previous).subspan(at, block),
                                std::span(data).subspan(at).begin()
                            );
                        }
                        for (unsigned copy : {0, 1})
                        {
                            if (!(mask & (1U << (2 * leg + copy))))
                            {
                                const auto at = (bank + 1) * block - (2 - copy) * sector;
                                std::ranges::copy(
                                    std::span(previous).subspan(at + tear, sector - tear),
                                    std::span(data).subspan(at + tear).begin()
                                );
                            }
                        }
                    }
                    const auto selected = wl::inspect(config, devices(cut)).selected;
                    check(selected.generation == generation - (!mask && !phase), "wrong paired election");
                    if (!phase && mask == 1 && tear == 17)
                    {
                        // Only one new sector survived. A second cut
                        // at any repair write must keep that evidence.
                        auto repaired = cut;
                        {
                            const wl::writer restart(config, devices(repaired));
                        }
                        for (std::size_t site = 0; site < repaired.scheduler->events; ++site)
                        {
                            auto interrupted = cut;
                            interrupted.scheduler->plan = fault_plan{site, fault_kind::torn, 140};
                            try
                            {
                                const wl::writer restart(config, devices(interrupted));
                                check(false, "missed repair fault");
                            }
                            catch (const power_cut_event&)
                            {
                                auto cold = interrupted.fork(power_cut_policy::drop_all, site);
                                const wl::writer retry(config, devices(cold));
                                check(retry.durable() == selected, "repair lost sole new record");
                            }
                        }
                    }
                    recover(cut, floor ? end : prior);
                }
            }
        }
    }

    const auto refuses = [&](test_rig& media, std::string_view reason)
    {
        std::string found;
        try
        {
            wl::inspect(config, devices(media));
        }
        catch (const error& e)
        {
            found = e.what();
        }
        check(found == reason, "accepted impossible log heads");
    };

    // A floor advance replaces both banks before the next append. A
    // head from before it can name a segment that is already reused.
    small(log, "after release");
    log.commit();
    const test_rig first_commit(rig);
    const auto replayed = log.durable().generation;
    auto stale = rig;
    for (unsigned leg = 0; leg < legs; ++leg)
    {
        const auto at = (log.durable().generation % 2 + 1) * block - sector;
        const auto old = std::span(committed.media[leg]->bytes).subspan(at, sector);
        std::ranges::copy(old, std::span(stale.media[leg]->bytes).subspan(at).begin());
    }
    refuses(stale, "unreleased log bank");

    // One leg can miss the newest publication, never the last two.
    // Keep its complete body so that only the heads can show this.
    if (legs == 2)
    {
        small(log, "second");
        log.commit();
        small(log, "third");
        log.commit();
        auto behind = rig;
        const auto old = std::span(first_commit.media[1]->bytes).first(2 * block);
        std::ranges::copy(old, behind.media[1]->bytes.begin());
        // Tear the older bank. Three linked generations remain.
        const auto torn = (1 - replayed % 2) * block;
        for (unsigned i = 1; i <= 2; ++i)
        {
            behind.media[1]->bytes[torn + block - i * sector] ^= 1;
        }
        refuses(behind, "stale log leg");
    }
}

void cut_tests(std::uint32_t legs)
{
    auto config = binding_for(legs);
    auto rig = blank(legs);
    cut_matrix(rig, scenario::format);
    wl::format(config, devices(rig));
    {
        wl::writer log(config, devices(rig));
        small(log, "one");
        log.commit();
    }
    cut_matrix(rig, scenario::groups);

    // Interrupt immediately after A0 was published. Enumerate another
    // power cut at every barrier and FUA of the writable recovery itself.
    rig.restart();
    auto original = rig.media[0]->bytes;
    test_rig complete(rig);
    unsigned ack = 0;
    exercise(complete, ack);
    const auto& trace = complete.scheduler->trace;
    auto first = std::ranges::find(trace, "disk-0:fua:0");
    check(first != trace.end(), "commits use FUA");
    rig.scheduler->plan = fault_plan{static_cast<std::size_t>(first - trace.begin()), fault_kind::crash_after};
    ack = 0;
    try
    {
        exercise(rig, ack);
        check(false, "missing cut during initial A");
    }
    catch (const power_cut_event&)
    {
        check(ack == 0, "A alone was not acknowledged");
    }
    cut_matrix(rig, scenario::repair, 0, 3);
    if (legs == 2)
    {
        // Either leg can win either phase. Start from the cut just
        // after A0, with both bodies flushed and both old B copies.
        auto next = rig;
        {
            wl::writer log(config, devices(next));
        }
        for (unsigned prior : {0, 1})
        {
            auto old = prior ? next : rig;
            if (!prior)
            {
                std::copy_n(original.begin(), block, old.media[0]->bytes.begin());
            }
            else
            {
                wl::writer log(config, devices(next));
                log.release(log.durable().committed);
            }
            for (unsigned copy : {0, 1})
            {
                for (auto left : {0U, 512U, 4096U})
                {
                    for (auto right : {0U, 512U, 4096U})
                    {
                        auto cut = old;
                        for (unsigned leg : {0, 1})
                        {
                            auto bytes = copy * block + (leg ? right : left);
                            std::copy_n(next.media[leg]->bytes.begin(), bytes, cut.media[leg]->bytes.begin());
                        }
                        auto elected = check_prefix(cut, prior);
                        bool published = copy || left == block || right == block;
                        auto generation = 2 + prior + published;
                        check(elected.generation == generation, "concurrent head cut");
                        cut_matrix(cut, scenario::repair, prior, generation);
                    }
                }
            }
        }
    }
}
} // namespace

void write_log_media_tests()
{
    namespace poly = wl::format_v5::polynomial;
    byte_buffer sample(block);
    for (std::size_t n = 0; n < sample.size(); ++n)
    {
        sample[n] = static_cast<std::uint8_t>(n * 83 + 11);
    }
    for (unsigned n = 0; n < 257; ++n)
    {
        auto data = std::span(sample).first(n);
        auto sum = poly::sum<&poly::state::portable>({data});
        for (unsigned cut = 0; cut <= n; ++cut)
        {
            check(wl::format_v5::checksum({data.first(cut), {}, data.subspan(cut)}) == sum, "split log checksum");
        }
    }
    golden_images(1);
    golden_images(2);
    parallel_io(false);
    parallel_io(true);
    parallel_io(true, true);
    mirror_reuse();
    release_index();
    limits();
    file_restart();
}

void write_log_corruption_tests()
{
    mixed_legs();
    compact_frames();
    damage_fields();
    history();
    short_io();
}

void write_log_cut_tests()
{
    cut_tests(1);
    cut_tests(2);
    for (bool staged : {false, true})
    {
        sector_cuts(1, staged);
        sector_cuts(2, staged);
    }
}
} // namespace tau::shora::test
