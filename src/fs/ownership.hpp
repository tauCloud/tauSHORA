#pragma once
#include <tau/shora/fs/shora_fs.hpp>

namespace tau::shora
{
// One pass across all owners. Most 128 MiB regions are empty or a
// single run. Keep exact page bits only while the region has gaps.
namespace detail
{
class extent_ownership
{
    static constexpr unsigned pages = 32768;
    using bitmap = std::array<std::uint64_t, pages / 64>;

    struct region
    {
        unsigned first = 0, end = 0, used = 0;
        std::unique_ptr<bitmap> bits;
    };

    std::map<std::uint64_t, region> regions_;
    std::size_t bytes_ = 0;
    void insert(region& part, unsigned first, unsigned end);

public:
    void claim(std::uint64_t first, std::uint64_t count);

    std::size_t bitmap_bytes() const
    {
        return bytes_;
    }
};
} // namespace detail

struct shora_fs::tree_claims
{
    std::span<const stripe_zone_report> zones;
    stripe_array::pair_scan& scan;
    std::uint64_t start = 0;
    std::vector<std::uint64_t> bits{}, ends{};
    detail::extent_ownership occupied{};

    // Unbounded Format 3 check only. Proofs of adjacent live slices
    // can overlap even though their ownership is disjoint.
    struct interval
    {
        std::uint64_t lba = 0;
        std::uint32_t bytes = 0, before = 0, after = 0;
        std::uint32_t slot = none, physical = 0, proof = none;
    };

    // fsck needs the original links to repair intermediate checkpoints.
    // Most fragmented extents have only a final CRC.
    struct proof_chain
    {
        extent run;
        std::vector<std::uint32_t> cuts, slots;
    };

    static constexpr std::size_t max_intervals = 1U << 22;
    std::vector<proof_chain> proofs{};
    std::vector<interval> pending{};
    void verify(const shora_fs& fs);
};
} // namespace tau::shora
