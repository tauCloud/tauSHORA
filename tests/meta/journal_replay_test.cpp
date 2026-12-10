// RFC 0023 4.6 step 4: the shared-core contract of journal_replay::apply with a mock sink. The core
// validates and sequences entries; band ownership is the sink's, checked once per transaction
// (S1-8a1) through end_transaction.
#include <tau/shora/meta/journal.hpp>
#include <tau/shora/meta/journal_replay.hpp>
#include "../support/cases.hpp"
#include "../support/harness.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace tau::shora::test
{
namespace
{
namespace jr = journal_replay;

struct mock_sink
{
    std::array<jr::zone_state, 4> zones{};
    std::string events; // 'Z' per zone delta, 'E' per ended transaction
    bool fail_end = false;

    static mock_sink& self(void* context)
    {
        return *static_cast<mock_sink*>(context);
    }

    static status state(void* context, std::uint32_t zone, jr::zone_state& out)
    {
        out = self(context).zones.at(zone);
        return {};
    }

    static status zone(void* context, const journal_format::zone_delta_view& delta)
    {
        auto& sink = self(context);
        auto& z = sink.zones.at(delta.fields.zone);
        z = {
            delta.fields.generation_after,
            delta.fields.sealed_after,
            delta.fields.band_after,
            delta.fields.tail_length_after
        };
        sink.events += 'Z';
        return {};
    }

    static status sums(void*, std::uint32_t, std::uint32_t, std::span<const std::uint32_t>)
    {
        return {};
    }

    static status end(void* context)
    {
        auto& sink = self(context);
        sink.events += 'E';
        if (sink.fail_end)
        {
            return fail(errc::corrupt, "mock band conflict");
        }
        return {};
    }

    jr::replay_sink table()
    {
        return {
            .state = state,
            .zone = zone,
            .sums = sums,
            .index = nullptr,
            .end_transaction = end,
            .context = this,
        };
    }
};

constexpr jr::replay_limits limits{
    .zones = 4,
    .width = 3,
    .bands = 8,
    .stripes = 7,
    .stripe_bytes = 4096,
    .block_size = 512,
    .indexes = 0,
    .max_context = 0,
};

// Two zone deltas in one group: zone 0 takes band 2 with a tail, zone 1 gains a tail on no band. Both
// leave a band that is owned by nobody in the mock, so the core has nothing to refuse.
byte_buffer two_deltas(std::uint32_t& entries)
{
    const byte_buffer tail(512, 0x42);
    journal_transaction txn(64_KiB, 1_MiB);
    for (std::uint32_t zone = 0; zone < 2; ++zone)
    {
        txn.add(
            journal_format::zone_delta{
                .fields =
                    {
                        .zone = zone,
                        .state_after = static_cast<std::uint8_t>(zone_state::closed),
                        .band_after = zone == 0 ? 2U : jr::no_band,
                        .width = 3,
                        .tail_length_after = 512,
                        .tail_crc_after = crc32c(tail),
                    },
                .sums = {},
                .tail_patch = tail,
            }
        );
    }
    check(txn.groups() == 1, "both deltas share one group");
    entries = txn.entries(0);
    const auto payload = txn.payload(0);
    return {payload.begin(), payload.end()};
}
} // namespace

void journal_replay_contract_tests()
{
    std::uint32_t entries = 0;
    const auto payload = two_deltas(entries);
    {
        mock_sink sink;
        const auto table = sink.table();
        check(jr::apply(payload, entries, limits, table, false).has_value(), "a middle group applies");
        check(sink.events == "ZZ", "a group without txn_end does not end the transaction");
    }
    {
        mock_sink sink;
        const auto table = sink.table();
        check(jr::apply(payload, entries, limits, table, true).has_value(), "the last group applies");
        check(sink.events == "ZZE", "txn_end ends the transaction once, after every entry");
        check(sink.zones[0].band == 2, "the core leaves band ownership to the sink");
    }
    {
        // Bytes after the last entry fail finish(): the transaction never ends.
        auto trailing = payload;
        trailing.resize(trailing.size() + 8);
        mock_sink sink;
        const auto table = sink.table();
        const auto applied = jr::apply(trailing, entries, limits, table, true);
        check(!applied && applied.code() == errc::corrupt && sink.events == "ZZ", "end_transaction follows finish()");
    }
    {
        mock_sink sink;
        sink.fail_end = true;
        const auto table = sink.table();
        const auto applied = jr::apply(payload, entries, limits, table, true);
        check(!applied && applied.code() == errc::corrupt, "an ownership conflict at the end fails the group");
    }
    {
        mock_sink sink;
        auto table = sink.table();
        table.end_transaction = nullptr;
        const auto applied = jr::apply(payload, entries, limits, table, false);
        check(!applied && applied.code() == errc::invalid && sink.events.empty(), "an incomplete sink is refused");
    }
}
} // namespace tau::shora::test
