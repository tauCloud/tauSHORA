#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace tau::shora
{
enum class damage_kind
{
    data_shard,
    parity,
    index_page,
    checkpoint_copy,
    journal_copy,
    tail_copy
};

// Roster slot and array logical zone. UINT32_MAX means unknown or inapplicable.
// Object identifies the checkpoint sequence, journal LSN or auxiliary byte offset.
// [first, first + length) is relative to the start of the logical zone.
struct scrub_finding
{
    damage_kind kind;
    std::uint32_t member;
    bool repairable;
    std::uint64_t object = 0;
    std::uint32_t zone = UINT32_MAX, stripe = UINT32_MAX;
    std::uint64_t generation = 0, first = 0, length = 0;
};

struct scrub_report
{
    static constexpr std::size_t limit = 64;
    std::array<std::uint64_t, 6> counts{};
    std::uint64_t errors = 0, unrepairable = 0, stripes = 0;
    // The original findings remain visible after a successful relocation.
    std::uint64_t repaired_zones = 0, repaired_shards = 0, failed_zones = 0;
    // Metadata replicas superseded by a verified checkpoint.
    std::uint64_t repaired_metadata = 0;
    // Journal findings within the last transaction before a checkpoint has
    // replaced the replayed log. A power cut during its write leaves the same
    // traces, so they are listed but are not evidence of damaged media.
    std::uint64_t interrupted = 0;
    // An unreadable parent can prevent verification of its descendants.
    bool complete = true;
    std::vector<scrub_finding> findings;

    void add(scrub_finding finding)
    {
        ++counts[static_cast<std::size_t>(finding.kind)];
        ++errors;
        unrepairable += !finding.repairable;
        if (findings.size() < limit)
        {
            findings.push_back(finding);
        }
    }

    bool resolved() const
    {
        return complete && !failed_zones && errors == repaired_shards + repaired_metadata + interrupted;
    }

    bool clean() const
    {
        return complete && errors == interrupted;
    }
};
} // namespace tau::shora
