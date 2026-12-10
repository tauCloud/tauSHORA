// RFC 0023 S1-4: the journal codec, member scan and merge, with fault matrix F1 (section 10.3).
#include <tau/shora/meta/journal_format.hpp>
#include "../support/cases.hpp"
#include "../support/harness.hpp"
#include "../support/journal_log.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tau::shora::test
{
namespace
{
using jf::acceptance;

template <class T>
void fails(const result<T>& r, errc code, std::string_view message, const char* what)
{
    check(!r.has_value() && r.code() == code && std::string_view(r.message()) == message, what);
}

std::string hex(std::span<const std::uint8_t> bytes)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (auto b : bytes)
    {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

// The golden vectors below come from tests/meta/journal_vectors.py, an independent Python encoder
// written from the 4.2 and 4.3 tables; they pin every byte of the version 1 format.
constexpr std::string_view golden_header_hex =
    "54534a524e4c30310100010027d09b31000102030405060708090a0b0c0d0e0f07000000000000002a00000000000000"
    "270000000000000028000000000000000300000000000000c10000004db2c6aa02000000010002000000000000000000";
constexpr std::string_view golden_payload_hex =
    "0100000045000000050000000200000000000000020000000000000004090000000a0000000b000000030000001111"
    "11112222222233333333000000000400000004000000310ac89261626364020000006c00000001000200000007000000"
    "0000000001a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf0900000000000000000000"
    "000000000000000000000000000000000000000000000000000000000000100000000403020101000400000002000000"
    "eeff";
constexpr std::uint32_t golden_group_crc = 0x87843b7f;

const std::array<std::uint32_t, 3> golden_sums{0x11111111, 0x22222222, 0x33333333};
const std::array<std::uint8_t, 4> golden_tail{'a', 'b', 'c', 'd'};
const std::array<std::uint8_t, 2> golden_patch_bytes{0xee, 0xff};

jf::zone_delta golden_zone_delta()
{
    return {
        .fields =
            {.zone = 5,
             .generation_before = 2,
             .generation_after = 2,
             .state_after = 4,
             .band_after = 9,
             .sealed_before = 10,
             .sealed_after = 11,
             .width = 3,
             .tail_offset = 0,
             .tail_length_after = 4,
             .tail_crc_after = crc32c(golden_tail)},
        .sums = golden_sums,
        .tail_patch = golden_tail,
    };
}

std::array<jf::index_change_record, 2> golden_changes()
{
    std::array<jf::index_change_record, 2> changes{};
    changes[0].key = 7;
    changes[0].present = true;
    for (std::size_t i = 0; i < jf::index_value_bytes; ++i)
    {
        changes[0].value[i] = static_cast<std::uint8_t>(0xa0 + i);
    }
    changes[1].key = 9;
    return changes;
}

jf::group_header golden_header()
{
    jf::group_header h{
        .flags = jf::txn_end_flag,
        .epoch = 7,
        .lsn = 42,
        .prev_on_member = 39,
        .durable_through = 40,
        .membership = 3,
        .entry_count = 2,
        .slot = 1,
        .replica = 0,
        .replica_count = 2,
    };
    for (std::size_t i = 0; i < h.incarnation.size(); ++i)
    {
        h.incarnation[i] = static_cast<std::uint8_t>(i);
    }
    return h;
}

byte_buffer golden_payload()
{
    const auto changes = golden_changes();
    const std::array<jf::context_patch, 1> patches{{{.offset = 4, .bytes = golden_patch_bytes}}};
    const jf::index_delta index{
        .index_slot = 1,
        .changes = changes,
        .context_length_after = 16,
        .context_crc_after = 0x01020304,
        .patches = patches,
    };
    const auto zone = golden_zone_delta();
    byte_buffer payload(value_or_throw(jf::entry_bytes(zone)) + value_or_throw(jf::entry_bytes(index)));
    byte_writer w(payload);
    check(jf::encode_zone_delta(w, zone).has_value(), "golden zone_delta encodes");
    check(jf::encode_index_delta(w, index).has_value(), "golden index_delta encodes");
    check(w.remaining() == 0, "golden entry sizes are exact");
    return payload;
}

void golden_vectors()
{
    const auto payload = golden_payload();
    check(hex(payload) == golden_payload_hex, "golden payload bytes");
    byte_buffer group(2 * jf::block_bytes, 0x77);
    auto size = jf::encode_group(golden_header(), payload, group);
    check(size && *size == jf::block_bytes, "golden group is one block");
    check(hex(std::span(group).first(jf::header_bytes)) == golden_header_hex, "golden header bytes");
    check(crc32c(std::span(group).first(jf::block_bytes)) == golden_group_crc, "golden group bytes and padding");
    check(group[jf::block_bytes] == 0x77, "encode_group writes only the padded group");
    // Offsets of 4.2, independently of the vectors.
    check(group[84] == 1 && group[85] == 0 && group[86] == 2 && group[10] == 1, "slot, replica, count, flags");
    check(group[40] == 42 && group[48] == 39 && group[56] == 40 && group[64] == 3 && group[32] == 7, "u64 fields");

    auto header = jf::decode_header(group);
    check(header.has_value(), "golden header decodes");
    check(header->lsn == 42 && header->payload_bytes == payload.size() && header->txn_end(), "decoded header");
    check(header->payload_crc == crc32c(payload) && header->incarnation == golden_header().incarnation, "crc");

    jf::entry_reader entries{std::span(group).subspan(jf::header_bytes, payload.size()), header->entry_count};
    auto first = entries.next();
    check(first && first->type == jf::entry_type::zone_delta, "first entry is a zone_delta");
    auto zone = jf::decode_zone_delta(first->body);
    check(zone.has_value(), "golden zone_delta decodes");
    check(zone->fields.zone == 5 && zone->fields.sealed_base() == 10 && zone->sums.size() == 3, "zone fields");
    check(zone->sums[2] == 0x33333333 && zone->tail_patch.size() == 4 && zone->tail_patch[3] == 'd', "zone body");
    auto second = entries.next();
    check(second && second->type == jf::entry_type::index_delta && entries.done(), "second entry");
    auto index = jf::decode_index_delta(second->body);
    check(index && index->change_count == 2 && index->patch_count == 1, "golden index_delta decodes");
    const auto c0 = index->change(0);
    const auto c1 = index->change(1);
    check(c0.key == 7 && c0.present && c0.value == golden_changes()[0].value, "first change");
    check(c1.key == 9 && !c1.present && c1.value == jf::index_change_record{}.value, "second change");
    jf::context_patch_reader patches(*index);
    auto patch = patches.next();
    check(patch && patch->offset == 4 && patch->bytes.size() == 2 && patch->bytes[1] == 0xff, "patch");
    check(patches.done() && !patches.next(), "one patch");
    check(entries.finish().has_value() && !entries.next(), "payload ends after its entries");
    check(jf::validate_payload(payload, 2).has_value(), "golden payload validates");
}

void header_rules()
{
    byte_buffer group(jf::block_bytes);
    check(jf::encode_group(golden_header(), golden_payload(), group).has_value(), "encode");
    // Every single-bit flip of the header breaks its CRC.
    for (std::size_t bit = 0; bit < jf::header_bytes * 8; ++bit)
    {
        auto copy = group;
        copy[bit / 8] ^= static_cast<std::uint8_t>(1U << (bit % 8));
        const auto decoded = jf::decode_header(copy);
        check(!decoded && decoded.code() == errc::corrupt, "a header bit flip is rejected");
    }
    fails(jf::decode_header(std::span(group).first(95)), errc::corrupt, "truncated journal group header", "short");
    auto reencoded = [&](std::size_t at, std::uint8_t value)
    {
        auto copy = group;
        copy[at] = value;
        std::array<std::uint8_t, jf::header_bytes> header{};
        std::memcpy(header.data(), copy.data(), header.size());
        std::memset(header.data() + 12, 0, 4);
        const auto crc = crc32c(header);
        for (std::size_t i = 0; i < 4; ++i)
        {
            copy[12 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
        }
        return copy;
    };
    fails(jf::decode_header(reencoded(0, 0)), errc::corrupt, "journal group magic mismatch", "magic");
    fails(jf::decode_header(reencoded(8, 2)), errc::corrupt, "unknown journal group format", "format");
    fails(jf::decode_header(reencoded(10, 3)), errc::corrupt, "journal group header has reserved bits set", "flags");
    fails(jf::decode_header(reencoded(11, 1)), errc::corrupt, "journal group header has reserved bits set", "flags");
    fails(jf::decode_header(reencoded(87, 1)), errc::corrupt, "journal group header has reserved bits set", "rsv");
    fails(jf::decode_header(reencoded(95, 1)), errc::corrupt, "journal group header has reserved bits set", "rsv");
    fails(
        jf::decode_header(reencoded(85, 2)),
        errc::corrupt,
        "journal group replica index is out of range",
        "replica index"
    );
    fails(
        jf::decode_header(reencoded(86, 0)),
        errc::corrupt,
        "journal group replica index is out of range",
        "replica count"
    );
    auto bad = golden_header();
    bad.flags = 2;
    check(jf::encode_header(bad, group).code() == errc::invalid, "encode rejects unknown flags");
    bad = golden_header();
    bad.replica = 2;
    check(jf::encode_header(bad, group).code() == errc::invalid, "encode rejects a replica index");
    check(jf::encode_header(golden_header(), std::span(group).first(95)).code() == errc::bounds, "short out");
    check(
        jf::encode_group(golden_header(), golden_payload(), std::span(group).first(4095)).code() == errc::bounds,
        "encode_group needs room for the padded group"
    );

    check(jf::group_bytes(0) == 4096 && jf::group_bytes(4000) == 4096 && jf::group_bytes(4001) == 8192, "sizes");
    check(jf::group_bytes(UINT32_MAX) % 4096 == 0 && jf::group_bytes(UINT32_MAX) > UINT32_MAX, "no overflow");
    byte_buffer empty_group(jf::block_bytes, 0x55);
    auto empty = jf::encode_group(golden_header(), {}, empty_group);
    check(empty && *empty == 4096 && empty_group[4095] == 0 && empty_group[96] == 0, "empty payload is padded");
    check(jf::decode_header(empty_group)->payload_crc == crc32c({}), "empty payload CRC");

    auto a = golden_header();
    auto b = a;
    b.slot = 0;
    b.replica = 1;
    b.prev_on_member = 3;
    check(jf::same_shared_fields(a, b), "per-copy fields are not shared");
    for (int field = 0; field < 10; ++field)
    {
        b = a;
        switch (field)
        {
            case 0:
                b.flags = 0;
                break;
            case 1:
                b.incarnation[3] ^= 1;
                break;
            case 2:
                ++b.epoch;
                break;
            case 3:
                ++b.lsn;
                break;
            case 4:
                --b.durable_through;
                break;
            case 5:
                ++b.membership;
                break;
            case 6:
                ++b.payload_bytes;
                break;
            case 7:
                ++b.payload_crc;
                break;
            case 8:
                ++b.entry_count;
                break;
            default:
                ++b.replica_count;
                break;
        }
        check(!jf::same_shared_fields(a, b), "every shared field is compared");
    }
}

void placement_rules()
{
    using jf::replica_layout;
    const jf::replica_config raid5{.layout = replica_layout::rotating, .members = 4, .replicas = 2};
    check(*jf::replica_slot(0, 0, raid5) == 0 && *jf::replica_slot(0, 1, raid5) == 1, "raid5 lsn 0");
    check(*jf::replica_slot(7, 0, raid5) == 3 && *jf::replica_slot(7, 1, raid5) == 0, "raid5 wraps");
    check(*jf::replica_slot(UINT64_MAX, 1, raid5) == (UINT64_MAX % 4 + 1) % 4, "no LSN overflow");
    const jf::replica_config raid6{.layout = replica_layout::rotating, .members = 5, .replicas = 3};
    check(*jf::replica_slot(9, 2, raid6) == 1, "raid6 third copy");
    const jf::replica_config raid10{.layout = replica_layout::mirror_pairs, .members = 6, .replicas = 2};
    for (std::uint64_t lsn = 0; lsn < 12; ++lsn)
    {
        const auto p = static_cast<std::uint32_t>(lsn % 3);
        check(*jf::replica_slot(lsn, 0, raid10) == p && *jf::replica_slot(lsn, 1, raid10) == p + 3, "raid10 pair");
    }
    check(jf::replica_slot(1, 2, raid10).code() == errc::invalid, "raid10 has two replicas");
    const jf::replica_config single{.layout = replica_layout::rotating, .members = 1, .replicas = 1};
    check(*jf::replica_slot(12345, 0, single) == 0, "single member");
    for (auto bad :
         {jf::replica_config{.layout = replica_layout::rotating, .members = 0, .replicas = 0},
          jf::replica_config{.layout = replica_layout::rotating, .members = 256, .replicas = 1},
          jf::replica_config{.layout = replica_layout::rotating, .members = 3, .replicas = 4},
          jf::replica_config{.layout = replica_layout::rotating, .members = 3, .replicas = 0},
          jf::replica_config{.layout = replica_layout::mirror_pairs, .members = 5, .replicas = 2},
          jf::replica_config{.layout = replica_layout::mirror_pairs, .members = 4, .replicas = 3},
          jf::replica_config{.layout = static_cast<replica_layout>(9), .members = 4, .replicas = 2}})
    {
        check(jf::validate(bad).code() == errc::invalid, "invalid placement rejected");
    }

    journal_log log(raid5);
    auto d = log.descriptor;
    check(jf::validate(d).has_value(), "test descriptor is valid");
    for (int field = 0; field < 6; ++field)
    {
        auto bad = d;
        switch (field)
        {
            case 0:
                bad.next_lsn = 0;
                break;
            case 1:
                bad.region_bytes = 256_KiB + 512;
                break;
            case 2:
                bad.group_max_bytes = 4096 + 512;
                break;
            case 3:
                bad.group_max_bytes = 0;
                break;
            case 4:
                bad.group_max_bytes = 128_KiB;
                break;
            default:
                bad.replicas.replicas = 9;
                break;
        }
        check(jf::validate(bad).code() == errc::invalid, "invalid descriptor rejected");
    }

    // check_header classifies each mismatch on its own.
    const auto lsn = log.group(100, true);
    const auto good = log.headers.at(lsn);
    check(jf::check_header(good, d, 0).has_value(), "a fresh group matches");

    struct mismatch
    {
        void (*edit)(jf::group_header&);
        std::uint32_t slot;
        const char* message;
    };

    const std::array<mismatch, 9> mismatches{{
        {[](jf::group_header& h) { h.incarnation[0] ^= 1; }, 0, "journal group belongs to another incarnation"},
        {[](jf::group_header& h) { --h.epoch; }, 0, "journal group belongs to another epoch"},
        {[](jf::group_header& h) { ++h.membership; }, 0, "journal group belongs to another journal membership"},
        {[](jf::group_header& h) { h.replica_count = 3; }, 0, "journal group has the wrong replica count"},
        {[](jf::group_header&) {}, 1, "journal group was written for another member"},
        {[](jf::group_header& h) { h.replica = 1; }, 0, "journal group replica index does not match its placement"},
        {[](jf::group_header& h) { h.durable_through = h.lsn; }, 0, "journal group durable_through is out of range"},
        {[](jf::group_header& h) { h.durable_through = 98; }, 0, "journal group durable_through is out of range"},
        {[](jf::group_header& h) { h.payload_bytes = 32_KiB; }, 0, "journal group exceeds group_max_bytes"},
    }};
    for (const auto& m : mismatches)
    {
        auto h = good;
        m.edit(h);
        fails(jf::check_header(h, d, m.slot), errc::corrupt, m.message, "check_header classification");
    }
    auto early = good;
    early.lsn = 96; // placed on slot 0 too, but before the epoch
    early.durable_through = 95;
    fails(jf::check_header(early, d, 0), errc::corrupt, "journal group LSN precedes the epoch", "early LSN");
}

void entry_rules()
{
    // Framing.
    const auto payload = golden_payload();
    auto framed = [&](std::size_t at, std::uint8_t value)
    {
        auto copy = payload;
        copy[at] = value;
        return jf::validate_payload(copy, 2);
    };
    fails(framed(1, 1), errc::corrupt, "journal entry has reserved bits set", "entry flags");
    fails(framed(2, 1), errc::corrupt, "journal entry has reserved bits set", "entry reserved");
    fails(framed(0, 3), errc::unsupported, "journal entry type is reserved for a later format", "job_progress");
    fails(framed(0, 4), errc::unsupported, "journal entry type is reserved for a later format", "stripe_intent");
    fails(framed(0, 0), errc::unsupported, "unknown journal entry type", "type 0");
    fails(framed(0, 9), errc::unsupported, "unknown journal entry type", "type 9");
    fails(framed(4, 0xff), errc::corrupt, "truncated record", "body past the payload");
    fails(jf::validate_payload(payload, 3), errc::corrupt, "truncated record", "too many entries");
    fails(jf::validate_payload(payload, 1), errc::corrupt, "trailing record bytes", "too few entries");
    auto extra = payload;
    extra.push_back(0);
    fails(jf::validate_payload(extra, 2), errc::corrupt, "trailing record bytes", "trailing payload byte");
    fails(jf::validate_payload(std::span(payload).first(5), 1), errc::corrupt, "truncated record", "torn header");
    check(jf::validate_payload({}, 0).has_value(), "an empty payload is valid");
    jf::entry_reader none({}, 0);
    check(none.done() && none.next().code() == errc::invalid && none.finish().has_value(), "no entries");

    // zone_delta rules, through the encoder (errc::invalid) and the decoder (errc::corrupt).
    struct zone_case
    {
        void (*edit)(jf::zone_delta_fields&);
        const char* message;
    };

    const std::array<zone_case, 5> zone_cases{{
        {[](jf::zone_delta_fields& f) { f.generation_after = 1; }, "zone_delta generation goes backwards"},
        {[](jf::zone_delta_fields& f) { f.width = 0; }, "zone_delta width is invalid"},
        {[](jf::zone_delta_fields& f) { f.sealed_after = 9; }, "zone_delta sealed count goes backwards"},
        {[](jf::zone_delta_fields& f) { f.tail_offset = 4; }, "zone_delta patches a tail that it replaces"},
        {[](jf::zone_delta_fields& f) { f.tail_length_after = 8; },
         "zone_delta tail patch does not produce tail_length_after"},
    }};
    for (const auto& c : zone_cases)
    {
        auto delta = golden_zone_delta();
        c.edit(delta.fields);
        if (delta.fields.width == 0 || delta.fields.sealed_after < delta.fields.sealed_base())
        {
            delta.sums = {};
        }
        byte_buffer out(1024);
        byte_writer w(out);
        fails(jf::encode_zone_delta(w, delta), errc::invalid, c.message, "zone_delta encoder rule");
        check(w.position() == 0, "a rejected entry writes nothing");
        // The same fields on media: write the body by hand.
        byte_writer raw(out);
        const auto& f = delta.fields;
        check(
            raw.u32(f.zone) && raw.u64(f.generation_before) && raw.u64(f.generation_after) && raw.u8(f.state_after)
                && raw.u32(f.band_after) && raw.u32(f.sealed_before) && raw.u32(f.sealed_after) && raw.u32(f.width),
            "raw zone_delta fields"
        );
        for (auto sum : delta.sums)
        {
            check(raw.u32(sum).has_value(), "raw sum");
        }
        check(
            raw.u32(f.tail_offset) && raw.u32(static_cast<std::uint32_t>(delta.tail_patch.size()))
                && raw.u32(f.tail_length_after) && raw.u32(f.tail_crc_after) && raw.bytes(delta.tail_patch),
            "raw zone_delta tail"
        );
        fails(jf::decode_zone_delta(raw.written()), errc::corrupt, c.message, "zone_delta decoder rule");
    }
    {
        auto delta = golden_zone_delta();
        delta.sums = std::span(golden_sums).first(2);
        byte_buffer out(1024);
        byte_writer w(out);
        fails(
            jf::encode_zone_delta(w, delta),
            errc::invalid,
            "zone_delta sum count does not match its newly sealed stripes",
            "sum count"
        );
        byte_writer tiny{std::span(out).first(10)};
        check(jf::encode_zone_delta(tiny, golden_zone_delta()).code() == errc::bounds, "short output");
        // A generation change replaces everything: sums start at stripe 0.
        delta = golden_zone_delta();
        delta.fields.generation_after = 3;
        delta.fields.sealed_after = 1;
        delta.sums = golden_sums;
        byte_writer reset(out);
        check(jf::encode_zone_delta(reset, delta).has_value(), "reset delta encodes");
        jf::entry_reader entries(reset.written(), 1);
        auto decoded = jf::decode_zone_delta(entries.next()->body);
        check(decoded && decoded->fields.sealed_base() == 0 && decoded->sums.size() == 3, "reset delta");
        // An append patch on an unchanged zone.
        delta = golden_zone_delta();
        delta.fields.sealed_after = 10;
        delta.sums = {};
        delta.fields.tail_offset = 4;
        delta.fields.tail_length_after = 8;
        byte_writer append(out);
        check(jf::encode_zone_delta(append, delta).has_value(), "append patch encodes");
        auto body = std::span(out).subspan(jf::entry_header_bytes, append.position() - jf::entry_header_bytes);
        check(jf::decode_zone_delta(body).has_value(), "append patch decodes");
        fails(jf::decode_zone_delta(body.first(body.size() - 1)), errc::corrupt, "truncated record", "torn patch");
        // A huge sealed range cannot make the decoder read past the body.
        auto huge = byte_buffer(body.begin(), body.end());
        huge[32] = 0xff; // the high byte of sealed_after
        fails(jf::decode_zone_delta(huge), errc::corrupt, "truncated record", "huge sum count");
    }

    // index_delta rules.
    auto changes = golden_changes();
    const std::array<jf::context_patch, 1> patches{{{.offset = 4, .bytes = golden_patch_bytes}}};
    jf::index_delta index{
        .index_slot = 1,
        .changes = changes,
        .context_length_after = 16,
        .context_crc_after = 0,
        .patches = patches,
    };
    byte_buffer out(1024);
    auto encode_index = [&]
    {
        byte_writer w(out);
        return jf::encode_index_delta(w, index);
    };
    changes[1].key = 7;
    fails(encode_index(), errc::invalid, "index_delta keys are not strictly ascending", "duplicate key");
    changes[1].key = 6;
    fails(encode_index(), errc::invalid, "index_delta keys are not strictly ascending", "descending key");
    changes[1].key = 9;
    changes[1].value[5] = 1;
    fails(encode_index(), errc::invalid, "index_delta removal carries a value", "absent value");
    changes[1].value[5] = 0;
    index.context_length_after = 5;
    fails(encode_index(), errc::invalid, "index_delta context patch exceeds context_length_after", "patch bound");
    index.context_length_after = 6;
    check(encode_index().has_value(), "a patch may end at the context end");
    const auto body = std::span(out).subspan(jf::entry_header_bytes, *jf::entry_bytes(index) - jf::entry_header_bytes);
    check(jf::decode_index_delta(body).has_value(), "valid index body decodes");
    auto edited = [&](std::size_t at, std::uint8_t value)
    {
        byte_buffer copy(body.begin(), body.end());
        copy[at] = value;
        return jf::decode_index_delta(copy);
    };
    fails(edited(2, 3), errc::corrupt, "truncated record", "change count past the body");
    fails(edited(4, 0x01), errc::corrupt, "index_delta has too many changes", "65,537 changes");
    fails(edited(6 + 8, 2), errc::corrupt, "index_delta presence flag is invalid", "presence flag");
    fails(edited(6 + 41, 7), errc::corrupt, "index_delta keys are not strictly ascending", "decoded duplicate");
    fails(edited(6 + 41 + 9, 1), errc::corrupt, "index_delta removal carries a value", "decoded absent value");
    fails(edited(6 + 82, 5), errc::corrupt, "index_delta context patch exceeds context_length_after", "decoded");
    fails(edited(6 + 82 + 8, 2), errc::corrupt, "truncated record", "patch count past the body");
    fails(edited(6 + 82 + 14, 3), errc::corrupt, "truncated record", "patch length past the body");
    auto trailing = byte_buffer(body.begin(), body.end());
    trailing.push_back(0);
    fails(jf::decode_index_delta(trailing), errc::corrupt, "trailing record bytes", "index trailing byte");
    std::vector<jf::index_change_record> many(jf::max_index_changes + 1);
    for (std::size_t i = 0; i < many.size(); ++i)
    {
        many[i].key = i;
    }
    index.changes = many;
    byte_writer w(out);
    fails(jf::encode_index_delta(w, index), errc::invalid, "index_delta has too many changes", "encoder bound");
    index.changes = std::span(many).first(jf::max_index_changes);
    index.patches = {};
    check(
        jf::entry_bytes(index).value() == jf::entry_header_bytes + 16 + std::size_t{65536} * 41,
        "65,536 changes fit"
    );
}

// Expected scan output: the LSNs placed on `slot` in order, all chained.
std::vector<std::pair<std::uint64_t, acceptance>> chained_on(const journal_log& log, std::uint32_t slot)
{
    std::vector<std::pair<std::uint64_t, acceptance>> out;
    for (const auto& [lsn, copies] : log.copies)
    {
        for (const auto& copy : copies)
        {
            if (copy.slot == slot)
            {
                out.emplace_back(lsn, acceptance::chained);
            }
        }
    }
    return out;
}

std::vector<std::pair<std::uint64_t, acceptance>> summary(const std::vector<jf::scan_record>& records)
{
    std::vector<std::pair<std::uint64_t, acceptance>> out;
    out.reserve(records.size());
    for (const auto& r : records)
    {
        out.emplace_back(r.lsn, r.how);
    }
    return out;
}

// Replaces the expectation for `lsn`: removed when `how` is empty.
void expect(std::vector<std::pair<std::uint64_t, acceptance>>& e, std::uint64_t lsn, const acceptance* how)
{
    for (auto it = e.begin(); it != e.end(); ++it)
    {
        if (it->first == lsn)
        {
            if (how == nullptr)
            {
                e.erase(it);
            }
            else
            {
                it->second = *how;
            }
            return;
        }
    }
    check(false, "expected LSN is placed on the member");
}

// LSNs on `slot` after `lsn`, in order.
std::vector<std::uint64_t> later_on(const journal_log& log, std::uint32_t slot, std::uint64_t lsn)
{
    std::vector<std::uint64_t> out;
    for (const auto& [l, copies] : log.copies)
    {
        for (const auto& copy : copies)
        {
            if (copy.slot == slot && l > lsn)
            {
                out.push_back(l);
            }
        }
    }
    return out;
}

// A RAID5-like log (4 members, 2 replicas) over the rings of an older epoch, with transactions of 1-3
// groups and groups of 1-3 blocks. The last transaction ends at the last group.
journal_log raid5_log()
{
    journal_log log({.layout = jf::replica_layout::rotating, .members = 4, .replicas = 2});
    for (int i = 0; i < 40; ++i)
    {
        log.group(300 + 97 * i, i % 3 != 1);
    }
    log.restart(12);
    const std::array<std::size_t, 14> patches{100, 5000, 9000, 200, 4000, 4500, 50, 8000, 3000, 7000, 1, 0, 6000, 300};
    for (std::size_t i = 0; i < patches.size(); ++i)
    {
        log.group(patches[i], i % 3 == 0 || i == patches.size() - 1);
    }
    return log;
}

const acceptance damaged = acceptance::damaged;
const acceptance resynced = acceptance::resynced;
const acceptance chained = acceptance::chained;

void check_scan(journal_log& log, std::uint32_t slot, const std::vector<std::pair<std::uint64_t, acceptance>>& e)
{
    auto records = journal_scan(log, slot);
    check(records.has_value(), "scan succeeds");
    check(summary(*records) == e, "exact scan classification");
}

void scan_faults()
{
    const auto base = raid5_log();
    for (std::uint32_t slot = 0; slot < 4; ++slot)
    {
        auto log = base;
        jf::scan_result result;
        auto records = journal_scan(log, slot, &result);
        check(records && summary(*records) == chained_on(log, slot), "clean scan");
        check(result.end_offset == log.tail[slot] && result.resyncs == 0, "clean scan end");
        // A repeated scan is identical.
        auto again = journal_scan(log, slot);
        check(again && again->size() == records->size(), "repeated scan");
        for (std::size_t i = 0; i < records->size(); ++i)
        {
            check(
                (*again)[i].offset == (*records)[i].offset && (*again)[i].how == (*records)[i].how
                    && (*again)[i].lsn == (*records)[i].lsn
                    && (*again)[i].durable_through == (*records)[i].durable_through,
                "repeated scan record"
            );
        }
    }

    // Byte flips in every header byte, in the payload and in the padding of every copy on slot 1.
    const std::uint32_t slot = 1;
    for (const auto& [lsn, copies] : base.copies)
    {
        if (copies[0].slot != slot && copies[1].slot != slot)
        {
            continue;
        }
        const auto& copy = base.copy_on(lsn, slot);
        const auto payload_bytes = base.headers.at(lsn).payload_bytes;
        const auto later = later_on(base, slot, lsn);
        for (std::size_t at = 0; at < copy.bytes; at += at < jf::header_bytes ? 1 : 509)
        {
            auto log = base;
            log.rings.media[slot][copy.offset + at] ^= 0x10;
            auto e = chained_on(base, slot);
            if (at < jf::header_bytes)
            {
                expect(e, lsn, nullptr);
                if (!later.empty())
                {
                    expect(e, later.front(), &resynced);
                }
            }
            else if (at < jf::header_bytes + payload_bytes)
            {
                expect(e, lsn, &damaged);
            }
            check_scan(log, slot, e);
            // The other replica keeps the merged log complete.
            auto merged = journal_merge_slots(log, journal_all_slots(log));
            check(merged.merged && merged.merged->end_lsn == log.next_lsn && !merged.merged->loss, "flip merge");
        }
    }

    // Tears at every 512 B: only a prefix of the copy reached the medium; the rest is the old epoch.
    for (auto lsn : {base.next_lsn - 1, base.next_lsn - 6})
    {
        const auto copy = base.copy_on(lsn, base.copies.at(lsn)[0].slot);
        const auto payload_bytes = base.headers.at(lsn).payload_bytes;
        // The old epoch's bytes, as raid5_log wrote them before restarting the rings.
        journal_log older({.layout = jf::replica_layout::rotating, .members = 4, .replicas = 2});
        for (int i = 0; i < 40; ++i)
        {
            older.group(300 + 97 * i, i % 3 != 1);
        }
        for (std::uint64_t t = 0; t <= copy.bytes; t += 512)
        {
            auto log = base;
            auto& ring = log.rings.media[copy.slot];
            std::memcpy(
                ring.data() + copy.offset + t,
                older.rings.media[copy.slot].data() + copy.offset + t,
                copy.bytes - t
            );
            auto e = chained_on(base, copy.slot);
            const auto later = later_on(base, copy.slot, lsn);
            if (t == 0)
            {
                expect(e, lsn, nullptr);
                if (!later.empty())
                {
                    expect(e, later.front(), &resynced);
                }
            }
            else if (t < jf::header_bytes + payload_bytes)
            {
                expect(e, lsn, &damaged);
            }
            check_scan(log, copy.slot, e);
        }
    }

    // Stale or misdirected headers at a chain position (valid CRC): the position is skipped and the next
    // group on the member is accepted by resync. A header whose only fault is prev_on_member becomes a
    // gap marker in place.
    const auto target = base.next_lsn - 5;
    const auto slot_t = base.copies.at(target)[0].slot;
    const auto after = later_on(base, slot_t, target);
    check(!after.empty(), "the target has a later group on its member");
    using edit = void (*)(jf::group_header&);
    for (edit e :
         {edit{[](jf::group_header& h) { --h.epoch; }},
          edit{[](jf::group_header& h) { h.incarnation[15] ^= 1; }},
          edit{[](jf::group_header& h) { ++h.membership; }},
          edit{[](jf::group_header& h) { h.slot = static_cast<std::uint8_t>((h.slot + 2) % 4); }},
          edit{[](jf::group_header& h) { h.replica ^= 1; }},
          edit{[](jf::group_header& h) { h.durable_through = h.lsn; }},
          edit{[](jf::group_header& h) { h.lsn -= 4; }}})
    {
        auto log = base;
        log.rewrite_header(target, slot_t, e);
        auto expected = chained_on(base, slot_t);
        expect(expected, target, nullptr);
        expect(expected, after.front(), &resynced);
        check_scan(log, slot_t, expected);
    }
    {
        auto log = base;
        log.rewrite_header(target, slot_t, [](jf::group_header& h) { --h.prev_on_member; });
        auto expected = chained_on(base, slot_t);
        expect(expected, target, &resynced);
        check_scan(log, slot_t, expected);
    }
    {
        // An exact copy of an earlier group of the member at a later position: its LSN goes backwards.
        auto log = base;
        const auto earlier = chained_on(base, slot_t).front().first;
        const auto& from = log.copy_on(earlier, slot_t);
        const auto& to = log.copy_on(target, slot_t);
        check(from.bytes <= to.bytes, "earlier group fits");
        auto& ring = log.rings.media[slot_t];
        std::memmove(ring.data() + to.offset, ring.data() + from.offset, from.bytes);
        auto expected = chained_on(base, slot_t);
        expect(expected, target, nullptr);
        expect(expected, after.front(), &resynced);
        check_scan(log, slot_t, expected);
    }

    // Unreadable blocks: a header block behaves like an invalid header, a payload block like a damaged
    // payload.
    {
        auto log = base;
        const auto& c = log.copy_on(target, slot_t);
        log.rings.unreadable.insert({slot_t, c.offset});
        auto expected = chained_on(base, slot_t);
        expect(expected, target, nullptr);
        expect(expected, after.front(), &resynced);
        check_scan(log, slot_t, expected);
    }
    for (const auto& [lsn, copies] : base.copies)
    {
        if (copies[0].bytes > jf::block_bytes)
        {
            auto log = base;
            log.rings.unreadable.insert({copies[0].slot, copies[0].offset + jf::block_bytes});
            auto expected = chained_on(base, copies[0].slot);
            expect(expected, lsn, &damaged);
            check_scan(log, copies[0].slot, expected);
            break;
        }
    }
    {
        // Resync candidates need an intact payload: corrupt the header of the target and the payload of
        // the next group on the member; the one after is found if it lies in the window.
        auto log = base;
        auto& ring = log.rings.media[slot_t];
        const auto& c = log.copy_on(target, slot_t);
        ring[c.offset] ^= 1;
        const auto& n = log.copy_on(after.at(0), slot_t);
        ring[n.offset + jf::header_bytes] ^= 1;
        auto expected = chained_on(base, slot_t);
        expect(expected, target, nullptr);
        expect(expected, after.at(0), nullptr);
        if (after.size() > 1 && log.copy_on(after.at(1), slot_t).offset - c.offset <= log.descriptor.group_max_bytes)
        {
            expect(expected, after.at(1), &resynced);
        }
        else
        {
            for (std::size_t i = 1; i < after.size(); ++i)
            {
                expect(expected, after.at(i), nullptr);
            }
        }
        check_scan(log, slot_t, expected);
    }

    // Scan argument and capacity errors.
    {
        auto log = base;
        check(journal_scan(log, 0, nullptr, 2).code() == errc::resource, "scan capacity");
        std::vector<jf::scan_record> out(8);
        byte_buffer scratch(4096);
        check(
            jf::scan_member(log.descriptor, 0, 0, log.rings.source(), scratch, out).code() == errc::bounds,
            "scan scratch"
        );
        byte_buffer full(log.descriptor.group_max_bytes);
        check(jf::scan_member(log.descriptor, 0, 4, log.rings.source(), full, out).code() == errc::invalid, "slot");
        check(jf::scan_member(log.descriptor, 9, 0, log.rings.source(), full, out).code() == errc::bounds, "member");
    }
}

// The resync window: group_max_bytes past the invalid position, inclusive, and the cost of a log end.
void resync_window()
{
    const jf::replica_config single{.layout = jf::replica_layout::rotating, .members = 1, .replicas = 1};
    {
        // Groups of 7 blocks with a 32 KiB window.
        journal_log log(single, 1_MiB, 32_KiB);
        for (int i = 0; i < 5; ++i)
        {
            log.group(journal_patch_for_blocks(7), true);
        }
        const auto first = log.descriptor.next_lsn;
        auto one = log;
        one.rings.media[0][one.copy_on(first + 1, 0).offset + 3] ^= 1;
        check_scan(one, 0, {{first, chained}, {first + 2, resynced}, {first + 3, chained}, {first + 4, chained}});
        auto two = log;
        two.rings.media[0][two.copy_on(first + 1, 0).offset + 3] ^= 1;
        two.rings.media[0][two.copy_on(first + 2, 0).offset + 3] ^= 1;
        check_scan(two, 0, {{first, chained}});
        // Two invalid groups in a row exceed the window, so the chain ends: the scan never sees the later
        // headers, and with a single copy nothing proves the loss. This is the price of the bounded window.
        auto merged = journal_merge_slots(two, {0});
        check(merged.merged && merged.merged->stop_lsn == first + 1 && !merged.merged->loss, "window end");
    }
    {
        // A group of exactly group_max_bytes: the next group starts exactly at the window end.
        journal_log log(single, 1_MiB, 32_KiB);
        log.group(journal_patch_for_blocks(8), true);
        log.group(100, true);
        const auto first = log.descriptor.next_lsn;
        log.rings.media[0][0] ^= 1;
        check_scan(log, 0, {{first + 1, resynced}});
    }
    {
        // The log end costs at most one window of header reads past the last group.
        journal_log log(single, 1_MiB, 32_KiB);
        for (int i = 0; i < 20; ++i)
        {
            log.group(journal_patch_for_blocks(2), true);
        }
        log.restart(12);
        for (int i = 0; i < 3; ++i)
        {
            log.group(journal_patch_for_blocks(3), true);
        }
        log.rings.bytes_read = 0;
        jf::scan_result result;
        auto records = journal_scan(log, 0, &result);
        check(records && records->size() == 3 && result.end_offset == log.tail[0], "end over an old epoch");
        const auto window = log.descriptor.group_max_bytes + jf::block_bytes;
        check(log.rings.bytes_read <= log.tail[0] + window + jf::block_bytes, "one window past the log end");
        // An empty ring of a new member ends at once.
        journal_log fresh(single, 1_MiB, 32_KiB);
        fresh.rings.bytes_read = 0;
        auto none = journal_scan(fresh, 0, &result);
        check(none && none->empty() && result.end_offset == 0, "empty ring");
        check(fresh.rings.bytes_read <= window + jf::block_bytes, "empty ring costs one window");
    }
    {
        // The window is clamped to the region: a log that fills the ring ends cleanly.
        journal_log log(single, 128_KiB, 32_KiB);
        for (int i = 0; i < 32; ++i)
        {
            log.group(100, true);
        }
        jf::scan_result result;
        auto records = journal_scan(log, 0, &result);
        check(records && records->size() == 32 && result.end_offset == 128_KiB, "full ring");
        log.rings.media[0][31 * jf::block_bytes] ^= 1;
        check(journal_scan(log, 0)->size() == 31, "invalid last group of a full ring");
    }
}

// Finds 4 bytes at `at` that give `data` the CRC32C `target`. CRC32C is affine over GF(2), so the 32
// unknown bits solve a linear system.
void forge_crc(std::span<std::uint8_t> data, std::size_t at, std::uint32_t target)
{
    std::memset(data.data() + at, 0, 4);
    const auto c0 = crc32c(data);
    std::array<std::uint32_t, 32> columns{};
    for (unsigned j = 0; j < 32; ++j)
    {
        data[at + j / 8] = static_cast<std::uint8_t>(1U << (j % 8));
        columns[j] = crc32c(data) ^ c0;
        data[at + j / 8] = 0;
    }
    // Gaussian elimination on rows = CRC bits; each row is a 32-bit mask of unknowns plus the right side.
    std::array<std::uint64_t, 32> rows{};
    const auto rhs = target ^ c0;
    for (unsigned r = 0; r < 32; ++r)
    {
        std::uint64_t row = 0;
        for (unsigned j = 0; j < 32; ++j)
        {
            row |= std::uint64_t{(columns[j] >> r) & 1U} << j;
        }
        rows[r] = row | (std::uint64_t{(rhs >> r) & 1U} << 32);
    }
    for (unsigned col = 0; col < 32; ++col)
    {
        unsigned pivot = col;
        while (pivot < 32 && ((rows[pivot] >> col) & 1U) == 0)
        {
            ++pivot;
        }
        check(pivot < 32, "CRC forging system is singular");
        std::swap(rows[col], rows[pivot]);
        for (unsigned r = 0; r < 32; ++r)
        {
            if (r != col && ((rows[r] >> col) & 1U) != 0)
            {
                rows[r] ^= rows[col];
            }
        }
    }
    for (unsigned j = 0; j < 32; ++j)
    {
        if ((rows[j] >> 32) & 1U)
        {
            data[at + j / 8] |= static_cast<std::uint8_t>(1U << (j % 8));
        }
    }
    check(crc32c(data) == target, "forged CRC");
}

void merge_tests()
{
    using jf::replica_layout;
    // Clean logs of every placement merge completely, with every copy compared.
    for (auto config :
         {jf::replica_config{.layout = replica_layout::rotating, .members = 1, .replicas = 1},
          jf::replica_config{.layout = replica_layout::rotating, .members = 3, .replicas = 1},
          jf::replica_config{.layout = replica_layout::rotating, .members = 2, .replicas = 2},
          jf::replica_config{.layout = replica_layout::rotating, .members = 4, .replicas = 2},
          jf::replica_config{.layout = replica_layout::rotating, .members = 5, .replicas = 3},
          jf::replica_config{.layout = replica_layout::mirror_pairs, .members = 4, .replicas = 2},
          jf::replica_config{.layout = replica_layout::mirror_pairs, .members = 6, .replicas = 2}})
    {
        journal_log log(config);
        for (int i = 0; i < 12; ++i)
        {
            if (i % 3 == 2)
            {
                const auto stripes = static_cast<std::uint32_t>(i);
                log.group(journal_mixed_payload(log.next_lsn, stripes, 4 + stripes), 2, i % 4 != 1);
            }
            else
            {
                log.group(200 + 450 * i, i % 4 != 1);
            }
        }
        log.rings.bytes_read = 0;
        auto m = journal_merge_slots(log, journal_all_slots(log));
        check(m.merged.has_value(), "clean merge");
        const auto& r = *m.merged;
        check(r.first_lsn == 100 && r.end_lsn == log.next_lsn && r.stop_lsn == log.next_lsn, "clean range");
        check(!r.loss && jf::check_loss(r).has_value() && r.durable_through == log.next_lsn - 2, "no loss");
        check(m.groups.size() == 12, "every group merged");
        for (std::size_t i = 0; i < m.groups.size(); ++i)
        {
            const auto& g = m.groups[i];
            check(g.lsn == 100 + i && g.copy_count == config.replicas, "merged group and copies");
            for (std::uint8_t c = 0; c < g.copy_count; ++c)
            {
                check(log.copy_on(g.lsn, g.copies[c].member).offset == g.copies[c].offset, "every copy listed");
                check(c == 0 || g.copies[c - 1].member < g.copies[c].member, "copies in member order");
            }
            const auto& first = g.copies[0];
            byte_buffer group(jf::group_bytes(g.payload_bytes));
            check(journal_rings::read(&log.rings, first.member, first.offset, group).has_value(), "re-read");
            auto payload = std::span(group).subspan(jf::header_bytes, g.payload_bytes);
            check(
                crc32c(payload) == g.payload_crc
                    && byte_buffer(payload.begin(), payload.end()) == log.payloads.at(g.lsn),
                "payload"
            );
            check(jf::validate_payload(payload, g.entry_count).has_value(), "merged payload decodes");
        }
    }

    const auto base = raid5_log();
    const auto all = journal_all_slots(base);
    const auto x = base.next_lsn - 4;
    const auto sx = base.copies.at(x);

    // Shared header fields that the payload CRC does not cover must agree on every undamaged copy.
    using edit = void (*)(jf::group_header&);
    for (edit e :
         {edit{[](jf::group_header& h) { h.flags ^= jf::txn_end_flag; }},
          edit{[](jf::group_header& h) { --h.durable_through; }},
          edit{[](jf::group_header& h) { ++h.entry_count; }}})
    {
        auto log = base;
        log.rewrite_header(x, sx[1].slot, e);
        auto m = journal_merge_slots(log, all);
        fails(m.merged, errc::corrupt, "journal replicas disagree on shared header fields", "shared field");
        // Without the other copy the edited one is merged as is.
        auto alone = journal_merge_slots(log, {sx[1].slot, (sx[1].slot + 2) % 4});
        check(alone.merged.has_value(), "a single copy is not compared");
    }
    {
        // Payload bytes that differ under the same CRC.
        auto log = base;
        auto group = std::span(log.rings.media[sx[1].slot]).subspan(sx[1].offset, sx[1].bytes);
        const auto h = log.headers.at(x);
        auto payload = group.subspan(jf::header_bytes, h.payload_bytes);
        payload[payload.size() - 1] ^= 0x40;
        forge_crc(payload, payload.size() - 9, h.payload_crc);
        auto m = journal_merge_slots(log, all);
        fails(m.merged, errc::corrupt, "journal replicas disagree on payload bytes", "payload bytes");
        // A copy with a damaged payload is not compared.
        payload[0] ^= 1;
        auto skipped = journal_merge_slots(log, all);
        check(skipped.merged && skipped.merged->end_lsn == log.next_lsn, "damaged copy skipped");
        const auto& only = skipped.groups[x - log.descriptor.next_lsn];
        check(only.copy_count == 1 && only.copies[0].member == sx[0].slot, "the other copy is merged");
    }

    // Missing txn_end: the last transaction lost its final group on every copy.
    {
        journal_log log({.layout = replica_layout::rotating, .members = 4, .replicas = 2});
        log.group(100, true);
        log.group(100, false);
        log.group(100, true);
        const auto open = log.group(100, false);
        log.group(100, false);
        const auto last = log.group(100, true);
        for (const auto& c : log.copies.at(last))
        {
            log.rings.media[c.slot][c.offset + 40] ^= 1;
        }
        auto m = journal_merge_slots(log, all);
        check(m.merged && m.merged->stop_lsn == last && m.merged->end_lsn == open, "trailing txn dropped");
        check(m.groups.size() == open - 100 && !m.merged->loss, "no loss for an unacknowledged txn");
        // A log that simply ends inside a transaction.
        journal_log cut({.layout = replica_layout::rotating, .members = 4, .replicas = 2});
        cut.group(100, true);
        cut.group(100, false);
        auto c = journal_merge_slots(cut, all);
        check(c.merged && c.merged->stop_lsn == 102 && c.merged->end_lsn == 101 && c.groups.size() == 1, "cut");
    }

    // Proof of loss: a group of an acknowledged transaction has no undamaged copy, and a later header
    // says that transaction was durable.
    {
        auto log = base;
        const auto lost = log.descriptor.next_lsn + 4;
        for (const auto& c : log.copies.at(lost))
        {
            log.rings.media[c.slot][c.offset + 20] ^= 1;
        }
        auto m = journal_merge_slots(log, all);
        check(m.merged && m.merged->stop_lsn == lost && m.merged->loss, "proof of loss");
        check(m.merged->end_lsn == log.descriptor.next_lsn + 4, "state before the gap");
        check(m.groups.size() == 4, "groups before the gap");
        fails(
            jf::check_loss(*m.merged),
            errc::corrupt,
            "the journal proves that an acknowledged transaction is lost",
            "loss refused"
        );
        // Damaged copies still count as evidence.
        for (auto lsn = lost + 1; lsn < log.next_lsn; ++lsn)
        {
            for (const auto& c : log.copies.at(lsn))
            {
                log.rings.media[c.slot][c.offset + jf::header_bytes] ^= 1;
            }
        }
        auto damaged_only = journal_merge_slots(log, all);
        check(damaged_only.merged && damaged_only.merged->loss, "damaged headers prove loss");
    }
    {
        // Losing both copies of the last transaction is not provable.
        auto log = base;
        const auto last = log.next_lsn - 1;
        for (const auto& c : log.copies.at(last))
        {
            log.rings.media[c.slot][c.offset] ^= 1;
        }
        auto m = journal_merge_slots(log, all);
        check(m.merged && m.merged->stop_lsn == last && !m.merged->loss, "unprovable tail loss");
    }

    // Proof of loss from a header that the scan verified but did not accept (review finding 1). Mirror
    // with member 1 failed. On member 0, the acknowledged LSN 102 has an unreadable header block, and the
    // header of LSN 103, which says 102 is durable, is found only as a resync candidate whose payload
    // is torn.
    {
        journal_log log({.layout = replica_layout::rotating, .members = 2, .replicas = 2});
        for (int i = 0; i < 4; ++i)
        {
            log.group(100, true);
        }
        log.rings.unreadable.insert({0, log.copy_on(102, 0).offset});
        log.rings.media[0][log.copy_on(103, 0).offset + jf::header_bytes + 5] ^= 1;
        jf::scan_result scanned;
        auto records = journal_scan(log, 0, &scanned);
        check(records && records->size() == 2 && scanned.durable_through == 102, "rejected header seen");
        auto m = journal_merge_slots(log, {0});
        check(m.merged && m.merged->stop_lsn == 102 && m.merged->end_lsn == 102, "stops at the gap");
        check(m.merged->durable_through == 102 && m.merged->loss, "loss proven by a rejected candidate");
        // A header rejected off the chain also counts: 103 with a wrong prev_on_member and a torn payload.
        journal_log chain({.layout = replica_layout::rotating, .members = 2, .replicas = 2});
        for (int i = 0; i < 4; ++i)
        {
            chain.group(100, true);
        }
        chain.rings.unreadable.insert({0, chain.copy_on(102, 0).offset});
        chain.rewrite_header(103, 0, [](jf::group_header& h) { h.prev_on_member = 100; });
        chain.rings.media[0][chain.copy_on(103, 0).offset + jf::header_bytes + 5] ^= 1;
        auto c = journal_merge_slots(chain, {0});
        check(c.merged && c.merged->stop_lsn == 102 && c.merged->loss, "off-chain header proves loss");
    }

    // Re-read failures in the merge: a copy that cannot be read again, or no longer verifies, counts as
    // damaged, and the next copy takes its place (review finding 2).
    {
        static std::uint64_t lsn = 0;
        static std::uint32_t slot = 0;
        lsn = x;
        slot = std::min(sx[0].slot, sx[1].slot);
        const auto other = std::max(sx[0].slot, sx[1].slot);
        auto unreadable = base;
        auto m = journal_merge_slots(
            unreadable,
            all,
            4096,
            [](journal_log& l) { l.rings.unreadable.insert({slot, l.copy_on(lsn, slot).offset}); }
        );
        check(m.merged && m.merged->end_lsn == base.next_lsn && !m.merged->loss, "unreadable re-read skipped");
        const auto& g = m.groups[x - base.descriptor.next_lsn];
        check(g.copy_count == 1 && g.copies[0].member == other, "the next copy is promoted");
        auto changed = base;
        auto n = journal_merge_slots(
            changed,
            all,
            4096,
            [](journal_log& l) { l.rings.media[slot][l.copy_on(lsn, slot).offset + jf::header_bytes] ^= 1; }
        );
        check(n.merged && n.merged->end_lsn == base.next_lsn, "a copy that fails its CRC on re-read is skipped");
        check(n.groups[x - base.descriptor.next_lsn].copies[0].member == other, "promoted after a CRC failure");
        auto both = base;
        auto b = journal_merge_slots(
            both,
            all,
            4096,
            [](journal_log& l)
            {
                for (const auto& c : l.copies.at(lsn))
                {
                    l.rings.unreadable.insert({c.slot, c.offset});
                }
            }
        );
        check(b.merged && b.merged->stop_lsn == x && b.merged->loss, "no copy verifies on re-read");
    }

    // Degraded merges: missing members within and beyond the failure budget.
    {
        auto log = base;
        auto m = journal_merge_slots(log, {0, 2, 3});
        check(m.merged && m.merged->end_lsn == log.next_lsn && !m.merged->loss, "one member lost");
        auto lost = journal_merge_slots(log, {2, 3});
        const auto first_missing = (log.descriptor.next_lsn + 3) / 4 * 4; // placed on slots 0 and 1
        check(lost.merged && lost.merged->stop_lsn == first_missing && lost.merged->loss, "two adjacent lost");
    }
    {
        journal_log log({.layout = replica_layout::mirror_pairs, .members = 4, .replicas = 2});
        for (int i = 0; i < 10; ++i)
        {
            log.group(500, true);
        }
        auto across = journal_merge_slots(log, {1, 2});
        check(across.merged && across.merged->end_lsn == log.next_lsn, "raid10 loses one member per pair");
        auto pair = journal_merge_slots(log, {1, 3});
        check(pair.merged && pair.merged->stop_lsn == 100 && pair.merged->loss, "raid10 loses a pair");
    }
    {
        journal_log log({.layout = replica_layout::rotating, .members = 3, .replicas = 1});
        for (int i = 0; i < 6; ++i)
        {
            log.group(500, true);
        }
        auto m = journal_merge_slots(log, {0, 2});
        check(m.merged && m.merged->stop_lsn == 100 && m.merged->loss, "raid0 stops at the lost member");
    }

    // Argument and capacity errors.
    {
        auto log = base;
        check(journal_merge_slots(log, all, 3).merged.code() == errc::resource, "merge capacity");
        std::vector<jf::scan_record> records = journal_scan(log, 0).value();
        std::vector<jf::member_scan> twice{
            {.member = 0, .slot = 0, .records = records},
            {.member = 0, .slot = 0, .records = records},
        };
        byte_buffer a(log.descriptor.group_max_bytes);
        byte_buffer b(log.descriptor.group_max_bytes);
        std::vector<jf::merged_group> out(64);
        check(jf::merge(log.descriptor, twice, log.rings.source(), a, b, out).code() == errc::invalid, "dup slot");
        std::vector<jf::member_scan> wrong{{.member = 1, .slot = 1, .records = records}};
        check(jf::merge(log.descriptor, wrong, log.rings.source(), a, b, out).code() == errc::invalid, "not a scan");
        std::vector<jf::member_scan> one{{.member = 0, .slot = 0, .records = records}};
        check(
            jf::merge(log.descriptor, one, log.rings.source(), std::span(a).first(4096), b, out).code() == errc::bounds,
            "merge scratch"
        );
        check(jf::merge(log.descriptor, one, {}, a, b, out).code() == errc::invalid, "no source");
        auto oversized = records;
        oversized[0].payload_bytes = 1_MiB;
        std::vector<jf::member_scan> forged{{.member = 0, .slot = 0, .records = oversized}};
        check(jf::merge(log.descriptor, forged, log.rings.source(), a, b, out).code() == errc::invalid, "forged");
    }
}

// F5, context part (S1-7e): diff_context and patch_context against the byte oracle, through the codec.
void context_patches()
{
    std::uint64_t state = 0x5eed'c0de'7e57'0001ULL;
    auto next = [&](std::uint64_t bound)
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return (state >> 33) % bound;
    };
    // Encodes one index_delta carrying the patches, decodes it, and rebuilds `after` from `before`.
    auto roundtrip = [](std::span<const std::uint8_t> before,
                        std::span<const std::uint8_t> after,
                        std::span<const jf::context_patch> patches,
                        std::uint32_t crc)
    {
        const jf::index_delta delta{
            .index_slot = 3,
            .changes = {},
            .context_length_after = static_cast<std::uint32_t>(after.size()),
            .context_crc_after = crc,
            .patches = patches,
        };
        byte_buffer entry(value_or_throw(jf::entry_bytes(delta)));
        byte_writer w(entry);
        value_or_throw(jf::encode_index_delta(w, delta));
        const auto view = value_or_throw(jf::decode_index_delta(std::span(entry).subspan(jf::entry_header_bytes)));
        byte_buffer out(after.size() + 3, 0xee);
        const auto built = jf::patch_context(before, view, out);
        out.resize(after.size());
        // In place: `out` starts where `before` does, and the context may grow or shrink.
        byte_buffer in_place(std::max(before.size(), after.size()), 0xee);
        std::ranges::copy(before, in_place.begin());
        const auto again = jf::patch_context(std::span(in_place).first(before.size()), view, in_place);
        check(
            again.has_value() == built.has_value() && (!built || std::equal(out.begin(), out.end(), in_place.begin())),
            "a context patches in place as it does into another buffer"
        );
        return std::pair{built, out};
    };
    std::array<jf::context_patch, 64> out{};
    std::size_t sparse = 0;
    std::size_t whole = 0;
    for (int round = 0; round < 2000; ++round)
    {
        byte_buffer before(next(4) == 0 ? 0 : next(4096));
        for (auto& b : before)
        {
            b = static_cast<std::uint8_t>(next(3) ? next(256) : 0);
        }
        byte_buffer after = before;
        switch (next(4))
        {
            case 0: // a few scattered edits
                for (auto n = next(6); n-- && !after.empty();)
                {
                    after[next(after.size())] ^= static_cast<std::uint8_t>(1 + next(255));
                }
                break;
            case 1: // grow or shrink, then edit near the end
                after.resize(next(4096));
                if (!after.empty())
                {
                    after[after.size() - 1 - next(after.size())] = static_cast<std::uint8_t>(next(256));
                }
                break;
            case 2: // rewrite everything
                for (auto& b : after)
                {
                    b = static_cast<std::uint8_t>(next(256));
                }
                break;
            default: // unchanged, or a run of edits
                if (next(2) && !after.empty())
                {
                    const auto at = next(after.size());
                    for (auto i = at; i < std::min<std::size_t>(after.size(), at + next(300)); ++i)
                    {
                        after[i] = static_cast<std::uint8_t>(i);
                    }
                }
                break;
        }
        const auto count = value_or_throw(jf::diff_context(before, after, out));
        const auto patches = std::span(out).first(count);
        std::uint64_t carried = 0;
        for (const auto& p : patches)
        {
            check(
                !p.bytes.empty() && p.offset + p.bytes.size() <= after.size(),
                "a context patch is within the context"
            );
            carried += jf::context_patch_header_bytes + p.bytes.size();
        }
        const bool full = count == 1 && patches[0].offset == 0 && patches[0].bytes.size() == after.size();
        check(full || carried * 4 <= after.size(), "context patches carry at most a quarter of the context");
        sparse += full ? 0 : count;
        whole += full ? 1 : 0;
        const auto crc = crc32c(after);
        const auto [built, rebuilt] = roundtrip(before, after, patches, crc);
        check(built.has_value() && rebuilt == after, "patches rebuild the context from the committed one");
        fails(
            roundtrip(before, after, patches, crc ^ 1).first,
            errc::corrupt,
            "index_delta context checksum mismatch",
            "a context checksum mismatch"
        );
    }
    check(sparse > 1000 && whole > 300, "the oracle exercises both patch forms");
    // The patch budget: more runs than `out` holds fall back to the whole context.
    byte_buffer before(4096);
    byte_buffer after(4096);
    for (std::size_t i = 0; i < after.size(); i += 100)
    {
        after[i] = 1;
    }
    std::array<jf::context_patch, 4> few{};
    const auto count = value_or_throw(jf::diff_context(before, after, few));
    check(count == 1 && few[0].offset == 0 && few[0].bytes.size() == after.size(), "too many runs carry it all");
    check(value_or_throw(jf::diff_context(before, before, {})) == 0, "an unchanged context needs no patch");
    fails(jf::diff_context(before, after, {}), errc::invalid, "no room for a context patch", "no patch room");
    // Adjacent runs closer than a patch header join; farther ones stay apart.
    after.assign(4096, 0);
    after[10] = after[17] = after[40] = 1;
    check(
        value_or_throw(jf::diff_context(before, after, out)) == 2 && out[0].offset == 10 && out[0].bytes.size() == 8
            && out[1].offset == 40 && out[1].bytes.size() == 1,
        "runs join across gaps shorter than a patch header"
    );
    const auto [built, rebuilt] = roundtrip(before, after, std::span(out).first(2), crc32c(after));
    check(built.has_value(), "joined runs rebuild the context");
    jf::index_delta_view empty;
    empty.context_length_after = 8;
    empty.context_crc_after = crc32c(byte_buffer(8));
    byte_buffer small(4);
    fails(jf::patch_context(before, empty, small), errc::bounds, "index context buffer is too small", "short out");
    byte_buffer grown(8, 0xff);
    check(
        jf::patch_context(byte_buffer{}, empty, grown).has_value() && grown == byte_buffer(8),
        "a grown context starts from zeros"
    );
}
} // namespace

void journal_format_tests()
{
    golden_vectors();
    header_rules();
    placement_rules();
    entry_rules();
    context_patches();
}

void journal_scan_faults()
{
    scan_faults();
    resync_window();
}

void journal_merge_tests()
{
    merge_tests();
}
} // namespace tau::shora::test
