#pragma once

#include <tau/shora/array/stripe_array.hpp>

namespace tau::shora
{
// A single logged request. Only the session owner survives a handoff.
// Raw index pages belong to separate arenas and must match a fresh walk.
struct stripe_array::read_plan
{
    struct range
    {
        band_pin pin;
        zone_mapping zone;
        std::uint64_t start, size;
        std::vector<std::uint32_t> sums;
        byte_buffer bytes{};
        bool covers(
            const zone_mapping& now,
            std::uint64_t from,
            std::size_t length,
            std::span<const std::uint32_t> crcs
        ) const;
    };

    std::shared_ptr<stripe_array> owner;
    page_probe::batch mappings, checksums;
    page_probe files, stripes;
    std::vector<range> cold;
    // Verified replies of this request. Scattered pages can each pull a
    // whole shard into the shared cache and evict one another there.
    // The first part is bounded by the worker count. Charge the rest to
    // the inflight budget, and drop it before waiting for that budget.
    static constexpr std::size_t ready_limit = 4_MiB;
    std::vector<range> ready;
    std::size_t next = 0, kept = 0;

    // Replay a prediction whose checksum path was cold. Recheck the
    // sealed boundary and take fresh pins and credit on every walk.
    struct prediction
    {
        std::uint64_t next, from, to, stripes;
        bool paired;
    };

    std::optional<prediction> ahead;
    unsigned rounds = 0, attempts = 0, errors = 0;
    std::uint64_t through = 0;
    std::size_t held = 0;
    read_plan(const read_plan&) = delete;
    read_plan& operator=(const read_plan&) = delete;
    ~read_plan();
    void probe(
        const zone_mapping& zone,
        std::uint64_t start,
        std::span<std::uint8_t> out,
        std::vector<std::uint32_t> sums
    );

    read_plan(std::shared_ptr<stripe_array> array, page_probe::table& loading)
        : owner(std::move(array))
        , files{loading, {}, &mappings}
        , stripes{loading, {}, &checksums}
    {
    }

    byte_buffer read(const stripe_array& source, const std::string& id, std::uint64_t lba, std::size_t size);
    bool fetch();
    bool restart();
    void give_up() const;

    void check(std::uint64_t start)
    {
        if (!cold.empty() || !mappings.missing.empty() || !checksums.missing.empty())
        {
            // Separate cold runs in a partly cached request make progress.
            if (start > through)
            {
                through = start;
                attempts = 0;
            }
            throw page_probe::miss{};
        }
    }
};
} // namespace tau::shora
