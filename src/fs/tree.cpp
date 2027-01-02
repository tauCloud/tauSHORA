#include <tau/shora/base/byte_io.hpp>
#include "../array/read_plan.hpp"
#include "ownership.hpp"
#include "staging.hpp"

#include <algorithm>
#include <bit>
#include <ranges>
#include <unordered_map>

namespace tau::shora
{
namespace
{
constexpr std::uint8_t mapping = 5, checkpoints = 6;
constexpr std::uint64_t max_run = 8_MiB;
constexpr std::size_t per_slot = 12;
// An AVL tree of height 47 needs more than UINT32_MAX slots.
constexpr unsigned max_height = 46;
constexpr std::uint64_t window = 8_MiB * 8;

void claim_pages(std::span<std::uint64_t> bits, std::uint64_t start, std::uint64_t first, std::uint64_t count)
{
    const auto last = std::min(start + bits.size() * 64, first + count);
    for (auto i = std::max(first, start); i < last; ++i)
    {
        auto& word = bits[(i - start) / 64];
        const auto mask = std::uint64_t{1} << (i % 64);
        require(!(word & mask), errc::corrupt, "overlapping physical tree extents");
        word |= mask;
    }
}

void padding(std::span<const std::uint8_t> bytes)
{
    require(
        std::ranges::all_of(bytes, [](auto b) { return b == 0; }),
        errc::corrupt,
        "invalid extent metadata padding"
    );
}
} // namespace

void shora_fs::configure_split_cache(std::size_t bytes)
{
    if (bytes)
    {
        require_writable();
        require(format_version() == 3, errc::unsupported, "split cache requires shoraFS Format 3");
    }
    tree_stats_.split_cache_bytes = split_.configure(bytes);
}

encoder shora_fs::encode_tree(std::uint64_t ino, const extent& run)
{
    encoder e;
    e.bytes.reserve(64);
    e.u8(mapping);
    e.u64(ino);
    e.u64(run.offset);
    e.u32(static_cast<std::uint32_t>(run.length));
    e.u8(run.leading);
    e.u8(run.trailing);
    e.u8(0);
    e.u8(0);
    e.u64(run.lba);
    e.u64(run.generation);
    e.u32(run.crc);
    e.u32(run.left);
    e.u32(run.right);
    e.u8(run.height);
    e.u32(run.proof);
    e.u8(run.proof_shift);
    return e;
}

void shora_fs::edit::put_tree(std::uint64_t ino, const extent& run)
{
    put(run.slot, encode_tree(ino, run));
}

// The paged index owns the CoW pages and publishes a single new root. Logical
// slot numbers therefore survive rotations, GC and updates to neighboring
// slots. Only changed paths live in this transaction-local overlay.
struct shora_fs::extent_tree
{
    const shora_fs& fs;
    std::uint64_t ino;
    std::unordered_map<std::uint32_t, extent> dirty{};
    // A packed edit repeatedly visits shared ancestors during deletion,
    // rebalance and insertion. Cache only their original verified images
    // in this edit, after any placement-time GC has completed.
    mutable std::optional<std::unordered_map<std::uint32_t, extent>> original{};
    std::size_t original_limit = 2048;

    stripe_array::pair_scan* scan = nullptr;
    write_edge* edge = nullptr;
    stripe_array::read_plan* plan = nullptr;

    // Reuse within this edit can change the owner of a slot. Compare
    // the entire mapping, including checksums, proof, height and links.
    bool unchanged(const edit& tx, const extent& run) const
    {
        if (!original)
        {
            return false;
        }
        const auto old = original->find(run.slot);
        return old != original->end() && old->second == run && !tx.modified.contains(run.slot);
    }

    // Read the height without copying an entire resident node on every
    // AVL ascent. Callers consume the pointer before mutating the overlay.
    const extent* resident(std::uint32_t slot) const
    {
        if (auto it = dirty.find(slot); it != dirty.end())
        {
            return &it->second;
        }
        if (original)
        {
            if (auto it = original->find(slot); it != original->end() && !fs.array_.poisoned())
            {
                ++fs.tree_stats_.edit_hits;
                return &it->second;
            }
            ++fs.tree_stats_.edit_misses;
        }
        return nullptr;
    }

    extent get(std::uint32_t slot) const
    {
        if (const auto* run = resident(slot))
        {
            return *run;
        }
        return load(slot);
    }

    extent load(std::uint32_t slot) const
    {
        const auto raw = fs.tree_slot(slot, scan);
        // Inline checked little-endian reads from this fixed-size slot.
        // The ordinary bridge preserves the hosted error code and message.
        byte_reader d(raw);
        ++fs.tree_stats_.nodes_read;
        require(
            value_or_throw(d.u8()) == mapping && value_or_throw(d.u64()) == ino,
            errc::corrupt,
            "invalid extent tree owner"
        );
        extent run;
        run.offset = value_or_throw(d.u64());
        run.length = value_or_throw(d.u32());
        run.leading = value_or_throw(d.u8());
        run.trailing = value_or_throw(d.u8());
        require(!value_or_throw(d.u16()), errc::corrupt, "invalid extent length padding");
        run.lba = value_or_throw(d.u64());
        run.generation = value_or_throw(d.u64());
        run.crc = value_or_throw(d.u32());
        run.slot = slot;
        run.left = value_or_throw(d.u32());
        run.right = value_or_throw(d.u32());
        run.height = value_or_throw(d.u8());
        run.proof = value_or_throw(d.u32());
        run.proof_shift = value_or_throw(d.u8());
        require(run.proof_shift < region_size / page, errc::corrupt, "invalid extent proof shift");
        padding(std::span(raw).subspan(d.position()));
        require(
            (fs.scan_ || (run.height && run.height <= max_height)) && run.offset % page == 0 && run.offset <= INT64_MAX
                && run.length && run.proof_bytes() <= max_run && run.length <= INT64_MAX - run.offset
                && run.offset >= run.leading * page && (!run.sliced() || fs.version_ == 3)
                && run.lba / fs.zone_length_ < fs.streams_.size(),
            errc::corrupt,
            "invalid tree extent"
        );
        if (run.sliced() && run.proof != none)
        {
            // Each retained interval must intersect a mapped page. In
            // particular a split cannot grow a chain or pin a whole gap.
            require(
                region(run, run.offset) == 0
                    && region(run, run.end() - 1) == region(run, run.proof_start() + run.proof_bytes() - 1),
                errc::corrupt,
                "invalid extent proof coverage"
            );
        }
        fs.tree_stats_.max_height = std::max<unsigned>(fs.tree_stats_.max_height, run.height);
        if (original && original->size() < original_limit)
        {
            original->emplace(slot, run);
        }
        return run;
    }

    // Checkpoints include the implicit initial and final states in memory.
    // Record the phase in the mapping so a move can keep the original
    // proofs even if the new write pointer has different alignment.
    using states = std::vector<std::uint32_t>;

    std::uint8_t shift(const extent& run) const
    {
        if (fs.array_.unit_ % region_size)
        {
            return 0;
        }
        const auto physical = (run.lba % fs.zone_length_) / fs.sectors_;
        return static_cast<std::uint8_t>((physical - run.offset / page) % (region_size / page));
    }

    static std::size_t region(const extent& run, std::uint64_t at)
    {
        const auto shift = run.proof_shift * page;
        return (at + shift) / region_size - (run.proof_start() + shift) / region_size;
    }

    static std::uint64_t boundary(const extent& run, std::size_t i)
    {
        const auto shift = run.proof_shift * page;
        return i == 0 ? run.proof_start()
                      : std::min(
                            run.proof_start() + run.proof_bytes(),
                            ((run.proof_start() + shift) / region_size + i) * region_size - shift
                        );
    }

    static bool has_proofs(const extent& run)
    {
        // Migrated format 2 mappings only have a whole-run CRC.
        require(run.proof != none || run.proof_bytes() <= run_bytes, errc::corrupt, "missing extent checkpoints");
        return run.proof != none;
    }

    states proofs(
        const extent& run,
        const std::function<void(std::uint32_t)>& mark = {},
        std::size_t through = SIZE_MAX
    ) const
    {
        auto left = region(run, run.offset + run.physical() - 1);
        auto slot = run.proof;
        if (!has_proofs(run))
        {
            // Short runs and migrated Format 2 mappings can omit internal cuts.
            return {0, run.crc};
        }
        states cuts{0};
        cuts.reserve(left + 2);
        while (left)
        {
            require(slot != none, errc::corrupt, "short extent checkpoint chain");
            if (mark)
            {
                mark(slot);
            }
            auto raw = fs.tree_slot(slot, scan && scan->probe ? scan : nullptr);
            decoder d{raw};
            ++fs.tree_stats_.proofs_read;
            require(d.u8() == checkpoints && d.u32() == run.slot, errc::corrupt, "invalid checkpoint owner");
            slot = d.u32();
            const auto count = std::min(left, per_slot);
            require(d.u8() == count, errc::corrupt, "bad extent checkpoint count");
            for (std::size_t i = 0; i < count; ++i)
            {
                cuts.push_back(d.u32());
            }
            left -= count;
            padding(d.bytes.subspan(d.pos));
            if (left && through < cuts.size())
            {
                // Mount and edits validate the complete chain. A point read
                // can stop once it has both ends of its checksum interval.
                return cuts;
            }
        }
        require(slot == none, errc::corrupt, "long extent checkpoint chain");
        cuts.push_back(run.crc);
        return cuts;
    }

    static encoder checkpoint(std::uint32_t owner, std::uint32_t next, std::span<const std::uint32_t> values)
    {
        encoder e;
        e.bytes.reserve(64);
        e.u8(checkpoints);
        e.u32(owner);
        e.u32(next);
        e.u8(static_cast<std::uint8_t>(values.size()));
        for (auto value : values)
        {
            e.u32(value);
        }
        return e;
    }

    static void store(edit& tx, extent& run, const states& cuts)
    {
        run.crc = cuts.back();
        run.slot = tx.allocate();
        run.proof = none;
        // A short Format 3 run can still cross a shard. Keep that cut
        // so every page can be read with just its own interval.
        if (tx.version != 3 && run.physical() <= region_size)
        {
            return;
        }
        // Allocate backwards so every link names the next populated slot.
        for (std::size_t end = cuts.size() - 2; end;)
        {
            const auto first = (end - 1) / per_slot * per_slot;
            auto e = checkpoint(run.slot, run.proof, std::span(cuts).subspan(first + 1, end - first));
            run.proof = tx.allocate();
            tx.put(run.proof, std::move(e));
            end = first;
        }
    }

    // Keep the existing streaming CRC as the authority. At each page
    // boundary remove the previous CRC's contribution to obtain a hint
    // without a second pass over the payload.
    static std::uint32_t page_checksums(
        std::uint32_t crc,
        std::span<const std::uint8_t> data,
        std::span<std::uint32_t> hints
    )
    {
        if (hints.empty())
        {
            return extend_crc32c(crc, data);
        }
        require(hints.size() * page == data.size(), errc::corrupt, "invalid split proof span");
        for (auto& hint : hints)
        {
            const auto before = crc;
            crc = extend_crc32c(crc, data.first(page));
            hint = crc ^ advance(before, page);
            data = data.subspan(page);
        }
        return crc;
    }

    byte_buffer checked(const extent& run, const states& cuts, std::size_t first, std::size_t last) const
    {
        fs.validate_extent(run, fs.array_.report_volume_zone(fs.volume_, run.lba / fs.zone_length_));
        // A partial page and its retained neighbour can need the same
        // interval. Reuse only the exact range before any intervening
        // publication. Both callers still check the current proof below.
        const auto read = [&](std::uint64_t lba, std::size_t size)
        {
            if (edge && edge->transaction == fs.transaction_ && edge->lba == lba && edge->bytes.size() == size)
            {
                return std::move(edge->bytes);
            }
            if (!plan)
            {
                return fs.read_tree_blocks(lba, size);
            }
            auto bytes = plan->read(fs.array_, fs.volume_, lba, size);
            fs.tree_stats_.payload_read += size;
            return bytes;
        };
        if (run.proof == none)
        {
            auto bytes = read(run.proof_lba(fs.sectors_), run.proof_bytes());
            require(crc32c(bytes) == run.crc, errc::corrupt, "bad tree extent checksum");
            fs.split_.remember(run.proof_lba(fs.sectors_) / fs.sectors_, run.generation, bytes);
            return bytes;
        }
        const auto start = boundary(run, first);
        auto bytes = read(
            run.proof_lba(fs.sectors_) + (start - run.proof_start()) / fs.array_.block_size(),
            boundary(run, last) - start
        );
        for (auto i = first; i < last; ++i)
        {
            auto part = std::span(bytes).subspan(boundary(run, i) - start, boundary(run, i + 1) - boundary(run, i));
            std::array<std::uint32_t, region_size / page> scratch{};
            auto hints = std::span(scratch).first(fs.split_.enabled() ? part.size() / page : 0);
            require(
                page_checksums(cuts.at(i), part, hints) == cuts.at(i + 1),
                errc::corrupt,
                "bad tree extent checkpoint"
            );
            auto first_page = run.proof_lba(fs.sectors_) / fs.sectors_ + (boundary(run, i) - run.proof_start()) / page;
            for (auto crc : hints)
            {
                fs.split_.put(first_page++, run.generation, crc);
            }
        }
        return bytes;
    }

    static void extend(
        states& cuts,
        const extent& run,
        std::uint64_t logical,
        std::span<const std::uint8_t> bytes,
        std::span<std::uint32_t> hints = {}
    )
    {
        logical += run.proof_shift * page;
        auto crc = cuts.back();
        if (logical % region_size && cuts.size() > 1)
        {
            cuts.pop_back();
        }
        while (!bytes.empty())
        {
            auto count = std::min(bytes.size(), region_size - logical % region_size);
            const auto pages = hints.empty() ? 0 : count / page;
            crc = page_checksums(crc, bytes.first(count), hints.first(pages));
            hints = hints.subspan(pages);
            cuts.push_back(crc);
            logical += count;
            bytes = bytes.subspan(count);
        }
    }

    void audit(
        const extent& run,
        const states& cuts,
        std::span<const std::uint32_t> slots,
        std::span<const std::uint8_t> data
    ) const
    {
        auto& scan = *fs.scan_;
        scan.slot = run.slot;
        states actual{0};
        extend(actual, run, run.proof_start(), data);
        // Never bless a new whole-extent CRC. Only the intermediate cuts
        // are derived, and only for a valid, fully linked checkpoint chain.
        require(actual.back() == run.crc, errc::corrupt, "bad tree extent checksum");
        ++scan.report.extents;
        scan.report.data_bytes += run.physical();
        if (slots.empty())
        {
            return; // A migrated Format 2 extent may have no internal cuts.
        }
        require(actual.size() == cuts.size(), errc::corrupt, "invalid checkpoint layout");
        for (std::size_t i = 0; i < slots.size(); ++i)
        {
            const auto first = i * per_slot + 1;
            const auto count = std::min(per_slot, actual.size() - 1 - first);
            auto values = std::span(actual).subspan(first, count);
            if (!std::ranges::equal(values, std::span(cuts).subspan(first, count)))
            {
                const auto next = i + 1 < slots.size() ? slots[i + 1] : none;
                scan.fix(slots[i], checkpoint(run.slot, next, values), "rebuild partial checksums");
            }
        }
    }

    // A disjoint edit may split the same region at many boundaries.
    // Retain one checked region until the walk advances beyond it.
    struct split_source
    {
        states cuts;
        byte_buffer data{};
        std::uint64_t start = 0, verified = UINT64_MAX;
        std::array<std::uint32_t, region_size / page + 1> prefixes{};
    };

    std::uint32_t prefix(const extent& run, split_source& source, std::uint64_t& pos, bool upper) const
    {
        if (pos == run.proof_start() + run.proof_bytes())
        {
            return run.crc;
        }
        const auto i = region(run, pos);
        const auto start = boundary(run, i);
        if (start == pos)
        {
            return source.cuts.at(i);
        }
        if (source.data.empty() || start < source.start || pos > source.start + source.data.size())
        {
            if (fs.split_.enabled())
            {
                // A complete split interval fits in one fixed array, even
                // when disjoint updates cut it at several page boundaries.
                const auto at = (pos - start) / page;
                if (source.verified == start)
                {
                    return source.prefixes.at(at);
                }
                fs.validate_extent(run, fs.array_.report_volume_zone(fs.volume_, run.lba / fs.zone_length_));
                source.verified = UINT64_MAX;
                source.prefixes[0] = source.cuts.at(i);
                const auto count = (boundary(run, i + 1) - start) / page;
                const auto outcome = fs.split_.resolve(
                    run.proof_lba(fs.sectors_) / fs.sectors_ + (start - run.proof_start()) / page,
                    run.generation,
                    std::span(source.prefixes).first(count + 1),
                    source.cuts.at(i + 1),
                    advance
                );
                if (outcome == detail::split_cache::result::hit)
                {
                    ++fs.tree_stats_.split_cache_hits;
                    source.verified = start;
                    return source.prefixes.at(at);
                }
                ++fs.tree_stats_.split_cache_misses;
                fs.tree_stats_.split_cache_rejects += outcome == detail::split_cache::result::rejected;
            }
            if (fs.version_ == 3)
            {
                // No prefix at the cut. Round out to the existing proof
                // rather than loading old data. History needs exact CRCs.
                pos = boundary(run, i + upper);
                return source.cuts.at(i + upper);
            }
            source.data = checked(run, source.cuts, i, i + 1);
            source.start = run.proof == none ? run.offset : start;
        }
        return extend_crc32c(source.cuts.at(i), std::span(source.data).subspan(start - source.start, pos - start));
    }

    // Rebase a cumulative CRC on a suffix. Appending the same bytes
    // to two CRCs advances their XOR linearly, independent of those bytes.
    // Cache the 32 basis vectors for each possible page-aligned step.
    // Replaying zeroes through every retained byte would make a 4 KiB
    // replacement near the start of an 8 MiB extent scan almost 16 MiB.
    static std::uint32_t advance(std::uint32_t delta, std::size_t bytes)
    {
        static const auto shifts = []
        {
            constexpr std::array<std::uint8_t, page> zeros{};
            std::array<std::array<std::uint32_t, 32>, region_size / page + 1> steps{};
            const auto base = crc32c(zeros);
            for (unsigned bit = 0; bit < 32; ++bit)
            {
                steps[0][bit] = 1U << bit;
                for (std::size_t i = 1; i < steps.size(); ++i)
                {
                    steps[i][bit] = extend_crc32c(steps[i - 1][bit], zeros) ^ base;
                }
            }
            return steps;
        }();
        require(bytes <= region_size && bytes % page == 0, errc::corrupt, "invalid checksum step");
        const auto& step = shifts[bytes / page];
        std::uint32_t value = 0;
        while (delta)
        {
            value ^= step[std::countr_zero(delta)];
            delta &= delta - 1;
        }
        return value;
    }

    states slice(const extent& run, split_source& source, extent& kept) const
    {
        auto first = kept.offset;
        auto end = first + kept.physical();
        if (run.proof == none && source.cuts.size() == 2 && region(run, run.proof_start() + run.proof_bytes() - 1))
        {
            // A migrated run can lack *all* interior checkpoints. Its
            // original CRC covers up to 256 pages, even on repeated cuts.
            kept.leading = static_cast<std::uint8_t>((first - run.proof_start()) / page);
            kept.trailing = static_cast<std::uint8_t>((run.proof_start() + run.proof_bytes() - end) / page);
            return source.cuts;
        }
        auto seed = prefix(run, source, first, false);
        const auto final = prefix(run, source, end, true);
        kept.leading = static_cast<std::uint8_t>((kept.offset - first) / page);
        kept.trailing = static_cast<std::uint8_t>((end - kept.offset - kept.physical()) / page);
        states result{0};
        auto previous = first;
        for (auto i = region(run, first) + 1; previous < end; ++i)
        {
            const auto at = std::min(end, boundary(run, i));
            // Remove the discarded prefix contribution from each state.
            if (seed)
            {
                seed = advance(seed, at - previous);
            }
            result.push_back((at == end ? final : source.cuts.at(i)) ^ seed);
            previous = at;
        }
        return result;
    }

    bool extendible(const extent& run) const
    {
        // An omitted cut in a legacy mapping would need a data read.
        return fs.version_ != 3 || (!run.sliced() && (run.proof != none || !region(run, run.end() - 1)));
    }

    split_source split_proofs(const extent& run, states cuts, bool retain) const
    {
        split_source source{std::move(cuts)};
        if (fs.version_ != 3 && retain && run.proof == none && region(run, run.offset + run.physical() - 1))
        {
            source.data = checked(run, source.cuts, 0, 1);
            source.start = run.offset;
            source.cuts = {0};
            extend(source.cuts, run, run.offset, source.data);
        }
        return source;
    }

    split_source retire(const extent& run, edit& tx, bool retain) const
    {
        auto cuts = proofs(run, [&](auto slot) { tx.released.push_back(slot); });
        tx.released.push_back(run.slot);
        tx.retired_sectors[run.lba / fs.zone_length_] += run.physical() / fs.array_.block_size();
        return split_proofs(run, std::move(cuts), retain);
    }

    void visit(
        std::uint32_t slot,
        std::uint64_t first,
        std::uint64_t end,
        const std::function<void(const extent&)>& callback,
        unsigned depth = 0
    ) const
    try
    {
        if (slot == none)
        {
            return;
        }
        require(depth < max_height, errc::corrupt, "extent tree too deep");
        const auto run = get(slot);
        if (run.offset > first)
        {
            visit(run.left, first, end, callback, depth + 1);
        }
        if (run.end() > first && run.offset < end)
        {
            try
            {
                callback(run);
            }
            catch (const stripe_array::page_probe::miss&)
            {
                if (!plan)
                {
                    throw;
                }
            }
        }
        if (run.end() < end)
        {
            visit(run.right, first, end, callback, depth + 1);
        }
    }

    catch (const stripe_array::page_probe::miss&)
    {
        // Other subtrees may expose more misses in the same batch.
        if (!plan)
        {
            throw;
        }
    }

    std::optional<extent> overlap(std::uint32_t slot, std::uint64_t first, std::uint64_t end) const
    {
        for (unsigned depth = 0; slot != none; ++depth)
        {
            require(depth < max_height, errc::corrupt, "extent tree too deep");
            auto run = get(slot);
            if (run.offset < end && run.end() > first)
            {
                return run;
            }
            slot = run.offset >= end ? run.left : run.right;
        }
        return {};
    }

    unsigned height(std::uint32_t slot) const
    {
        if (slot == none)
        {
            return 0;
        }
        if (const auto* run = resident(slot))
        {
            return run->height;
        }
        return load(slot).height;
    }

    std::uint32_t save(extent run)
    {
        run.height = static_cast<std::uint8_t>(1 + std::max(height(run.left), height(run.right)));
        dirty[run.slot] = run;
        return run.slot;
    }

    std::uint32_t rotate(extent run, bool left)
    {
        auto child = get(left ? run.right : run.left);
        if (left)
        {
            run.right = child.left;
            child.left = save(run);
        }
        else
        {
            run.left = child.right;
            child.right = save(run);
        }
        return save(child);
    }

    std::uint32_t balance(extent run)
    {
        auto l = height(run.left);
        auto r = height(run.right);
        if (l > r + 1)
        {
            auto child = get(run.left);
            if (height(child.left) < height(child.right))
            {
                run.left = rotate(child, true);
            }
            return rotate(run, false);
        }
        if (r > l + 1)
        {
            auto child = get(run.right);
            if (height(child.right) < height(child.left))
            {
                run.right = rotate(child, false);
            }
            return rotate(run, true);
        }
        run.height = static_cast<std::uint8_t>(1 + std::max(l, r));
        dirty[run.slot] = run;
        return run.slot;
    }

    std::uint32_t insert(std::uint32_t slot, const extent& added)
    {
        if (slot == none)
        {
            dirty[added.slot] = added;
            return added.slot;
        }
        auto run = get(slot);
        if (added.end() <= run.offset)
        {
            run.left = insert(run.left, added);
        }
        else
        {
            require(added.offset >= run.end(), errc::corrupt, "overlapping tree insertion");
            run.right = insert(run.right, added);
        }
        return balance(run);
    }

    std::uint32_t take_min(std::uint32_t slot, extent& result)
    {
        auto run = get(slot);
        if (run.left == none)
        {
            result = run;
            return run.right;
        }
        run.left = take_min(run.left, result);
        return balance(run);
    }

    // Join along the taller spine. The result grows by at most one
    // level above the taller input, so each ascent needs one balance.
    std::uint32_t join(std::uint32_t left, extent pivot, std::uint32_t right)
    {
        const auto l = height(left);
        const auto r = height(right);
        if (l > r + 1)
        {
            auto run = get(left);
            run.right = join(run.right, pivot, right);
            return balance(run);
        }
        if (r > l + 1)
        {
            auto run = get(right);
            run.left = join(left, pivot, run.left);
            return balance(run);
        }
        pivot.left = left;
        pivot.right = right;
        return save(pivot);
    }

    // Keep crossing runs on the inside of the cut. Each split visits
    // one path. On ascent the sibling is at most one level shorter
    // than the piece being joined to it. Extra join descents are paid
    // by increases in the heights of the two accumulating pieces.
    std::pair<std::uint32_t, std::uint32_t> split(std::uint32_t slot, std::uint64_t at, bool first)
    {
        if (slot == none)
        {
            return {none, none};
        }
        const auto run = get(slot);
        if (first ? run.end() <= at : run.offset < at)
        {
            const auto [left, right] = split(run.right, at, first);
            return {join(run.left, run, left), right};
        }
        const auto [left, right] = split(run.left, at, first);
        return {left, join(right, run, run.right)};
    }

    std::uint32_t drop(std::uint32_t slot, std::uint64_t first, std::uint64_t end)
    {
        const auto [left, rest] = split(slot, first, true);
        const auto right = split(rest, end, false).second;
        if (left == none || right == none)
        {
            return left == none ? right : left;
        }
        extent pivot;
        const auto tail = take_min(right, pivot);
        return join(left, pivot, tail);
    }

    std::uint32_t erase(std::uint32_t slot, std::uint64_t offset, const extent* replacement = nullptr)
    {
        auto run = get(slot);
        if (offset < run.offset)
        {
            run.left = erase(run.left, offset, replacement);
        }
        else if (offset > run.offset)
        {
            run.right = erase(run.right, offset, replacement);
        }
        else if (replacement)
        {
            // A subrange can take the same position. Use the links
            // after any earlier rotations in this edit.
            require(
                replacement->slot == slot && replacement->offset >= offset && replacement->end() <= run.end(),
                errc::corrupt,
                "invalid tree replacement"
            );
            auto next = *replacement;
            next.left = run.left;
            next.right = run.right;
            return save(next);
        }
        else
        {
            dirty.erase(slot);
            if (run.left == none || run.right == none)
            {
                return run.left == none ? run.right : run.left;
            }
            extent successor;
            const auto right = take_min(run.right, successor);
            successor.left = run.left;
            successor.right = right;
            return balance(successor);
        }
        return balance(run);
    }
};

// The volume lease serializes all slot mutations through the filesystem.
// Every publication advances transaction_, including GC, migration and
// reuse of retired slots. Never reuse verified bytes across that boundary.
std::array<std::uint8_t, 60> shora_fs::tree_slot(std::uint32_t slot, stripe_array::pair_scan* scan) const
{
    require(!scan || scan->transaction == transaction_, errc::corrupt, "mutation during tree walk");
    if (tree_cache_.empty())
    {
        tree_cache_.resize(512);
    }
    auto& entry = tree_cache_[slot % tree_cache_.size()];
    if (entry.slot == slot && entry.transaction == transaction_ && !array_.poisoned())
    {
        ++tree_stats_.slot_hits;
        return entry.bytes;
    }
    entry.bytes = read_slot(slot, scan);
    ++tree_stats_.slot_loads;
    entry.slot = slot;
    entry.transaction = transaction_;
    return entry.bytes;
}

void detail::extent_ownership::insert(region& part, unsigned first, unsigned end)
{
    if (!part.bits)
    {
        if (!part.used || first == part.end || end == part.first)
        {
            part.first = part.used ? std::min(part.first, first) : first;
            part.end = std::max(part.end, end);
            part.used = part.end - part.first;
            return;
        }
        require(end < part.first || first > part.end, errc::corrupt, "overlapping physical tree extents");
        part.bits = std::make_unique<bitmap>();
        bytes_ += sizeof(bitmap);
        claim_pages(*part.bits, 0, part.first, part.used);
    }
    claim_pages(*part.bits, 0, first, end - first);
    part.used += end - first;
    if (part.used == pages)
    {
        // Every insertion was disjoint. Keep the full run so any
        // subsequent claim in this region still fails.
        part.bits.reset();
        bytes_ -= sizeof(bitmap);
        part.first = 0;
        part.end = pages;
    }
}

void detail::extent_ownership::claim(std::uint64_t first, std::uint64_t count)
{
    while (count)
    {
        const auto begin = static_cast<unsigned>(first % pages);
        const auto size = static_cast<unsigned>(std::min<std::uint64_t>(count, pages - begin));
        insert(regions_[first / pages], begin, begin + size);
        first += size;
        count -= size;
    }
}

void shora_fs::claim_extent(tree_claims& claims, const extent& run, bool live)
{
    const auto zone = run.lba / zone_length_;
    // The volume lease keeps the reports from the start of load
    // stable for the whole ownership walk.
    require(zone < claims.zones.size(), errc::corrupt, "invalid extent zone");
    validate_extent(run, claims.zones[zone]);
    const auto first = run.lba / sectors_;
    const auto count = run.physical() / page;
    if (live)
    {
        live_.at(zone) += run.physical() / array_.block_size();
    }
    if (counts_)
    {
        claims.occupied.claim(first, count);
        auto& peak = tree_stats_.overlap_bitmap_bytes;
        peak = std::max(peak, claims.occupied.bitmap_bytes());
        return;
    }
    if (claims.bits.empty())
    {
        // Start with the first occupied window, even for a sparse file
        // high in the address space. All inodes share this same bitmap.
        const auto pages = checked_mul(streams_.size(), zone_length_ / sectors_);
        claims.start = first / window * window;
        claims.bits.resize((std::min(pages, window) + 63) / 64);
        tree_stats_.overlap_bitmap_bytes = claims.bits.size() * sizeof(std::uint64_t);
        if (pages > window)
        {
            claims.ends.resize(streams_.size());
        }
    }
    claim_pages(claims.bits, claims.start, first, count);
    if (!claims.ends.empty())
    {
        // validate_extent confines every extent to one zone. Increasing
        // disjoint intervals prove non-overlap across *all* owners in
        // that zone. Once out of order, require an exact bitmap check.
        auto& limit = claims.ends.at(zone);
        limit = first >= limit ? first + count : UINT64_MAX;
    }
}

std::uint64_t shora_fs::subtree_counts::get(std::uint32_t slot) const
{
    return slot == none ? 0 : blocks.at(slot / width)[slot % width];
}

void shora_fs::subtree_counts::set(std::uint32_t slot, std::uint64_t bytes)
{
    // The validated walk usually consumes adjacent slots. Map
    // insertions and the later merge leave existing blocks in place.
    if (recent == blocks.end() || recent->first != slot / width)
    {
        recent = blocks.try_emplace(slot / width).first;
    }
    recent->second[slot % width] = bytes;
}

// Readers still use blocks. Resolve the addresses now and allocate any
// new blocks privately. Existing blocks never move or disappear.
void shora_fs::subtree_counts::stage(std::uint32_t slot, std::uint64_t bytes)
{
    const auto it = blocks.find(slot / width);
    if (it == blocks.end())
    {
        fresh[slot / width][slot % width] = bytes;
        return;
    }
    auto& value = it->second[slot % width];
    if (value != bytes)
    {
        pending.emplace_back(&value, bytes);
    }
}

void shora_fs::subtree_counts::commit()
{
    blocks.merge(fresh);
    for (const auto& [value, bytes] : pending)
    {
        *value = bytes;
    }
    pending.clear();
}

// Count mapped pages starting before end, including a clipped last
// page. Each left subtree on the search path contributes in one lookup.
std::uint64_t shora_fs::tree_bytes(const inode& item, std::uint64_t end, const subtree_counts& counts) const
{
    const extent_tree tree{*this, item.info.ino};
    auto slot = item.tree_root;
    std::uint64_t bytes = 0;
    for (unsigned depth = 0; slot != none && end; ++depth)
    {
        require(depth < max_height, errc::corrupt, "extent tree too deep");
        const auto run = tree.get(slot);
        if (end <= run.offset)
        {
            slot = run.left;
            continue;
        }
        bytes += counts.get(run.left);
        if (end <= run.end())
        {
            return bytes + (end - run.offset + page - 1) / page * page;
        }
        bytes += run.physical();
        slot = run.right;
    }
    return bytes;
}

// Claims already checked each generation, zone and write pointer.
// Join neighbouring and overlapping proof intervals, retaining every
// checksum boundary, including bytes outside a clipped mapping.
void shora_fs::tree_claims::verify(const shora_fs& fs)
{
    const auto sector = fs.array_.block_size();
    const auto check = [&](const interval& part, std::span<const std::uint8_t> data)
    {
        if (part.proof != none)
        {
            const auto& chain = proofs[part.proof];
            extent_tree{fs, fs.scan_->ino}.audit(chain.run, chain.cuts, chain.slots, data);
            return;
        }
        if (fs.scan_)
        {
            fs.scan_->slot = part.slot;
        }
        require(extend_crc32c(part.before, data) == part.after, errc::corrupt, "bad tree extent checksum");
        if (fs.scan_)
        {
            ++fs.scan_->report.extents;
            fs.scan_->report.data_bytes += part.physical;
        }
    };
    std::ranges::sort(pending, {}, &interval::lba);
    for (std::size_t i = 0; i < pending.size();)
    {
        const auto first = i;
        const auto start = pending[i].lba;
        auto end = start + pending[i++].bytes / sector;
        std::uint64_t gaps = 0;
        while (i < pending.size() && pending[i].lba / fs.zone_length_ == start / fs.zone_length_)
        {
            const auto& next = pending[i];
            const auto stop = std::max(end, next.lba + next.bytes / sector);
            const auto gap = next.lba > end ? next.lba - end : 0;
            if (gap > region_size / sector || stop - start > run_bytes / sector || (gaps + gap) * 5 > stop - start)
            {
                break;
            }
            gaps += gap;
            end = stop;
            ++i;
        }
        byte_buffer bytes;
        try
        {
            if (fs.scan_)
            {
                fs.scan_->slot = pending[first].slot;
            }
            bytes = fs.read_tree_blocks(start, (end - start) * sector);
        }
        catch (const error& e)
        {
            // An unreadable gap must not condemn either neighbour.
            // Retry just the original requests to locate the bad slot.
            if (first + 1 == i || (e.code != errc::io && e.code != errc::unavailable && e.code != errc::corrupt))
            {
                throw;
            }
            for (auto j = first; j < i; ++j)
            {
                const auto& part = pending[j];
                if (fs.scan_)
                {
                    fs.scan_->slot = part.slot;
                }
                check(part, fs.read_tree_blocks(part.lba, part.bytes));
            }
            continue;
        }
        for (auto j = first; j < i; ++j)
        {
            const auto& part = pending[j];
            check(part, std::span(bytes).subspan((part.lba - start) * sector, part.bytes));
        }
    }
    pending.clear();
    proofs.clear();
}

void shora_fs::load_tree(
    inode& item,
    std::uint32_t slot,
    const std::function<void(std::uint32_t)>& mark,
    tree_claims& claims,
    bool check_data
)
{
    extent_tree tree{*this, item.info.ino};
    tree.scan = &claims.scan;
    std::uint64_t end = 0;
    auto load = [&](auto&& self, std::uint32_t current, unsigned depth) -> unsigned
    {
        if (current == none)
        {
            return 0;
        }
        require(depth < max_height && !item.info.directory, errc::corrupt, "invalid extent tree");
        mark(current);
        auto run = tree.get(current);
        const auto before = item.info.allocated;
        const auto left = self(self, run.left, depth + 1);
        require(run.offset >= end && run.end() <= item.info.size, errc::corrupt, "invalid logical tree extent");
        end = run.end();
        claim_extent(claims, run);
        if (scan_)
        {
            std::vector<std::uint32_t> slots;
            auto cuts = tree.proofs(
                run,
                [&](auto proof)
                {
                    mark(proof);
                    slots.push_back(proof);
                }
            );
            if (auto* reads = scan_->ordered)
            {
                // Capture every verified checksum interval, including the
                // final whole-extent CRC. Migrated runs can lack cuts.
                const auto band = reads->bands.at(run.lba / zone_length_);
                for (std::size_t i = 1; i < cuts.size(); ++i)
                {
                    require(reads->plan.size() < reads->limit, errc::no_space, "offline read plan exceeds budget");
                    const auto start = std::max(run.offset, extent_tree::boundary(run, i - 1));
                    const auto stop = slots.empty() ? run.end() : std::min(run.end(), extent_tree::boundary(run, i));
                    require(stop > start, errc::corrupt, "invalid offline checksum interval");
                    reads->plan.push_back(
                        {item.info.ino,
                         start,
                         run.proof_lba(sectors_)
                             + (extent_tree::boundary(run, i - 1) - run.proof_start()) / array_.block_size(),
                         static_cast<std::uint32_t>(stop - start),
                         band,
                         cuts[i - 1],
                         cuts[i],
                         static_cast<std::uint8_t>(i == 1 ? run.leading : 0),
                         static_cast<std::uint8_t>(i + 1 == cuts.size() ? run.trailing : 0)}
                    );
                }
                ++scan_->report.extents;
                scan_->report.data_bytes += run.physical();
            }
            else if (version_ == 3)
            {
                // Keep the entire proof span together. Only a verified
                // whole-run CRC can authorize a change to a checkpoint.
                auto& part = claims.pending.emplace_back(
                    tree_claims::interval{
                        run.proof_lba(sectors_),
                        static_cast<std::uint32_t>(run.proof_bytes()),
                        0,
                        run.crc,
                        run.slot,
                        static_cast<std::uint32_t>(run.physical())
                    }
                );
                if (!slots.empty())
                {
                    part.proof = static_cast<std::uint32_t>(claims.proofs.size());
                    claims.proofs.push_back({run, std::move(cuts), std::move(slots)});
                }
                if (claims.pending.size() == tree_claims::max_intervals || claims.proofs.size() == 16384)
                {
                    claims.verify(*this);
                }
            }
            else
            {
                scan_->slot = run.slot;
                tree.audit(run, cuts, slots, read_tree_blocks(run.proof_lba(sectors_), run.proof_bytes()));
            }
        }
        else if (check_data || extent_tree::has_proofs(run))
        {
            auto cuts = tree.proofs(run, mark);
            if (check_data && !bounded_ && version_ == 3)
            {
                auto lba = run.proof_lba(sectors_);
                for (std::size_t i = 1; i < cuts.size(); ++i)
                {
                    const auto size = run.proof == none
                                          ? run.proof_bytes()
                                          : extent_tree::boundary(run, i) - extent_tree::boundary(run, i - 1);
                    claims.pending.push_back({lba, static_cast<std::uint32_t>(size), cuts[i - 1], cuts[i]});
                    lba += size / array_.block_size();
                    if (claims.pending.size() == tree_claims::max_intervals)
                    {
                        claims.verify(*this);
                    }
                }
            }
            else if (check_data)
            {
                tree.checked(run, cuts, 0, cuts.size() - 1);
            }
        }
        item.info.allocated = checked_add(item.info.allocated, run.physical());
        const auto right = self(self, run.right, depth + 1);
        if (counts_)
        {
            counts_->set(current, item.info.allocated - before);
        }
        require(left <= right + 1 && right <= left + 1, errc::corrupt, "unbalanced extent tree");
        const auto height = 1 + std::max(left, right);
        if (run.height != height)
        {
            require(scan_, errc::corrupt, "invalid extent tree height");
            run.height = static_cast<std::uint8_t>(height);
            scan_->fix(current, encode_tree(item.info.ino, run), "restore AVL height");
        }
        return height;
    };
    load(load, slot, 0);
    if (scan_ && !claims.pending.empty())
    {
        // Keep the diagnostic inode current through the last read.
        claims.verify(*this);
    }
    item.tree_root = slot;
}

// Repeat the walk only for windows with unresolved claims. A zone may
// straddle a window boundary, so check every window it intersects.
void shora_fs::validate_trees(tree_claims claims, bool bounded) const
{
    if (claims.ends.empty())
    {
        return;
    }
    const auto zone_pages = zone_length_ / sectors_;
    const auto pages = checked_mul(streams_.size(), zone_pages);
    for (std::uint64_t start = 0; start < pages; start += window)
    {
        const auto stop = std::min(pages, start + window);
        const auto first = start / zone_pages;
        const auto count = (stop - 1) / zone_pages + 1 - first;
        const auto ends = std::span(claims.ends).subspan(first, count);
        if (start == claims.start || std::ranges::none_of(ends, [](auto n) { return n == UINT64_MAX; }))
        {
            continue;
        }
        std::ranges::fill(claims.bits, 0);
        const auto verify = [&](const inode& item)
        {
            walk_tree(
                item,
                [&](const extent& run) { claim_pages(claims.bits, start, run.lba / sectors_, run.physical() / page); }
            );
        };
        if (bounded)
        {
            auto previous = next_;
            for (auto slot = head_; slot != none;)
            {
                verify(decode_inode(slot, previous));
            }
            continue;
        }
        for (const auto& item : nodes_ | std::views::values)
        {
            verify(item);
        }
        if (catalogue_)
        {
            visit_history([&](const extent& run)
                          { claim_pages(claims.bits, start, run.lba / sectors_, run.physical() / page); });
        }
    }
}

std::uint32_t shora_fs::migrate_tree(const inode& item, edit& tx, const std::function<void()>& flush_batch)
{
    // In-order consumption of v2 records, post-order publication of shadow
    // pages. A batch boundary never leaves an allocated slot unpopulated.
    auto it = item.extents().begin();
    auto build = [&](auto&& self, std::size_t count) -> std::pair<std::uint32_t, unsigned>
    {
        if (!count)
        {
            return {none, 0};
        }
        const auto [left, l] = self(self, count / 2);
        const auto& old = (it++)->second;
        const auto [right, r] = self(self, count - 1 - count / 2);
        extent run{old.offset, old.length, old.lba, old.generation, old.crc, tx.allocate()};
        run.left = left;
        run.right = right;
        run.height = static_cast<std::uint8_t>(1 + std::max(l, r));
        tx.put_tree(item.info.ino, run);
        if (tx.changes.size() >= 128)
        {
            flush_batch();
        }
        return {run.slot, run.height};
    };
    return build(build, item.extents().size()).first;
}

void shora_fs::release_tree(const inode& item, edit& tx) const
{
    extent_tree tree{*this, item.info.ino};
    tree.visit(item.tree_root, 0, UINT64_MAX, [&](const extent& run) { tree.retire(run, tx, false); });
}

void shora_fs::walk_tree(
    const inode& item,
    const std::function<void(const extent&)>& visit,
    std::uint64_t first,
    std::uint64_t end
) const
{
    // Under the volume lease, a full walk invokes only read-only visitors.
    // No shortcut survives a visitor failure, the next inode, a GC move,
    // or the independent live-sector walk before reset.
    extent_tree tree{*this, item.info.ino};
    stripe_array::pair_scan scan{transaction_, (high_ + 31ULL) / 32};
    tree.scan = &scan;
    tree.visit(item.tree_root, first, end, visit);
}

// Keep only unvisited branch roots between turns. Re-find the inode
// under the guard and use the same verified slot loader for every node.
bool shora_fs::audit_tree_step(reference_audit& audit, std::size_t budget) const
{
    static_assert(max_height <= std::tuple_size_v<decltype(audit.pending)>);
    require(version_ == 3 && audit.scan.transaction == transaction_, errc::corrupt, "stale GC audit");
    auto current = nodes_.lower_bound(audit.inode);
    require(
        !audit.count || (current != nodes_.end() && current->first == audit.inode),
        errc::corrupt,
        "missing GC audit owner"
    );
    const auto push = [&](std::uint32_t slot, unsigned depth)
    {
        if (slot != none)
        {
            require(depth < max_height && audit.count < audit.pending.size(), errc::corrupt, "extent tree too deep");
            audit.pending[audit.count++] = {slot, depth};
        }
    };
    for (; current != nodes_.end(); ++current)
    {
        const auto& [ino, item] = *current;
        audit.inode = ino;
        if (!audit.count)
        {
            if (!budget)
            {
                return false;
            }
            --budget;
            require(item.extents().empty(), errc::corrupt, "unexpected legacy extents during GC audit");
            audit.scan = {transaction_, (high_ + 31ULL) / 32};
            push(item.tree_root, 0);
        }
        extent_tree tree{*this, ino};
        tree.scan = &audit.scan;
        while (audit.count)
        {
            if (!budget)
            {
                return false;
            }
            --budget;
            require(++audit.visited <= high_, errc::corrupt, "excessive GC extent count");
            const auto [slot, depth] = audit.pending[--audit.count];
            const auto run = tree.get(slot);
            audit.add(*this, ino, run);
            push(run.right, depth + 1);
            push(run.left, depth + 1);
        }
    }
    return true;
}

bool shora_fs::tree_overlaps(const inode& item, std::uint64_t first, std::uint64_t end) const
{
    return extent_tree{*this, item.info.ino}.overlap(item.tree_root, first, end).has_value();
}

// Cold scattered replay. Group the searches at each AVL depth before
// asking the radix index for the corresponding logical slots.
void shora_fs::prefetch_mappings(std::uint64_t ino, std::span<const std::uint64_t> offsets) const
{
    auto it = nodes_.find(ino);
    if (it == nodes_.end() || it->second.tree_root == none)
    {
        return;
    }
    const extent_tree tree{*this, ino};
    using search = std::pair<std::uint32_t, std::span<const std::uint64_t>>;
    std::vector<search> level{{it->second.tree_root, offsets}};
    for (unsigned depth = 0; !level.empty() && depth < max_height; ++depth)
    {
        std::vector<paged_index::index_change> keys;
        for (auto slot : std::views::keys(level))
        {
            keys.push_back({slot * 2ULL, {}});
        }
        array_.index(index_).tree->prefetch(keys);
        std::vector<search> next;
        for (const auto& [slot, positions] : level)
        {
            const auto run = tree.get(slot);
            const auto left = std::ranges::lower_bound(positions, run.offset);
            const auto right = std::ranges::lower_bound(positions, run.end());
            if (run.left != none && left != positions.begin())
            {
                next.emplace_back(run.left, std::span(positions.begin(), left));
            }
            if (run.right != none && right != positions.end())
            {
                next.emplace_back(run.right, std::span(right, positions.end()));
            }
        }
        level = std::move(next);
    }
}

std::optional<shora_fs::extent> shora_fs::tree_mapping(
    const inode& item,
    std::uint64_t offset,
    stripe_array::pair_scan* scan
) const
{
    extent_tree tree{*this, item.info.ino};
    tree.scan = scan;
    return tree.overlap(item.tree_root, offset, offset + 1);
}

std::uint64_t shora_fs::tree_end(const inode& item, std::uint64_t offset) const
{
    const auto run = tree_mapping(item, offset);
    return run ? run->end() : 0;
}

std::optional<std::uint64_t> shora_fs::seek(std::uint64_t ino, std::uint64_t offset, seek_target target) const
{
    require_live();
    const auto cold = bounded_ ? cold_inode(*bounded_, ino) : std::nullopt;
    require(cold || nodes_.contains(ino), errc::invalid, "missing inode");
    const auto& item = cold ? *cold : nodes_.at(ino);
    require(!item.info.directory, errc::invalid, "not a regular file");
    const auto size = visible(item.info).size;
    if (offset >= size)
    {
        return {};
    }

    // Find the next mapping or advance over the union of adjacent mappings.
    // A dirty page can fill a hole before the extent edit reaches the HDDs.
    extent_tree tree{*this, ino};
    while (offset < size)
    {
        auto next = size;
        auto end = offset;
        const auto consider = [&](std::uint64_t start, std::uint64_t stop)
        {
            if (start > offset)
            {
                next = std::min(next, start);
            }
            else
            {
                end = std::max(end, stop);
            }
        };
        auto slot = item.tree_root;
        for (unsigned depth = 0; slot != none; ++depth)
        {
            require(depth < max_height, errc::corrupt, "extent tree too deep");
            const auto run = tree.get(slot);
            consider(run.offset, run.end());
            if (end > offset)
            {
                break;
            }
            slot = run.offset > offset ? run.left : run.right;
        }
        if (item.legacy)
        {
            const auto& runs = item.extents();
            const auto after = runs.upper_bound(offset);
            if (after != runs.begin())
            {
                end = std::max(end, std::prev(after)->second.end());
            }
            if (after != runs.end())
            {
                next = after->first;
            }
        }
        if (stage_)
        {
            const auto it = stage_->dirty.lower_bound({ino, offset / page * page});
            if (it != stage_->dirty.end() && it->first.first == ino)
            {
                consider(it->first.second, it->first.second + page);
            }
        }
        if (append_ino_ == ino && !appending_.empty())
        {
            consider(window_offset_, window_offset_ + appending_.size());
        }
        if (target == seek_target::data)
        {
            if (end > offset)
            {
                return offset;
            }
            return next < size ? std::optional(next) : std::nullopt;
        }
        if (end == offset)
        {
            return offset;
        }
        offset = end;
    }
    return size;
}

std::function<void()> shora_fs::prepare_read_hint(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
try
{
    // Formats 3 and 4 share the live extent tree. History views have
    // their own selection and loss checks and never prepare these hints.
    if (version_ < 3 || !writable_ || enrolling_ || job_failed_ || stop_waiters_ || length != page || offset % page
        || (ino == append_ino_ && !appending_.empty()) || (stage_ && stage_->dirty.contains({ino, offset})))
    {
        return {};
    }
    require_live();
    const auto it = nodes_.find(ino);
    if (it == nodes_.end() || it->second.info.directory || offset >= it->second.info.size
        || length > it->second.info.size - offset || (cache_ && cache_->may_hit(ino, offset / page)))
    {
        return {};
    }
    return tree_read_hint(it->second, offset, nullptr);
}
catch (const error&)
{
    return {};
}
catch (const std::bad_alloc&)
{
    return {};
}

std::function<void()> shora_fs::tree_read_hint(
    const inode& item,
    std::uint64_t offset,
    stripe_array* logged,
    stripe_array::page_probe* probe
) const
{
    extent_tree tree{*this, item.info.ino};
    stripe_array::pair_scan path{transaction_, 0};
    if (probe)
    {
        path.probe = probe;
        tree.scan = &path;
    }
    const auto run = tree.overlap(item.tree_root, offset, offset + 1);
    if (!run || (!logged && run->end() < offset + page))
    {
        return {};
    }
    validate_extent(*run, array_.report_volume_zone(volume_, run->lba / zone_length_));
    // A point read checks an entire CRC interval. Legacy mappings lacking
    // internal checkpoints require the complete physical extent.
    const auto i = extent_tree::region(*run, offset);
    if (probe && run->proof != none)
    {
        // Demand needs the prefix chain through the end of this interval.
        (void)tree.proofs(*run, {}, i + 1);
    }
    const auto start = run->proof == none ? run->proof_start() : extent_tree::boundary(*run, i);
    const auto end = run->proof == none ? run->proof_start() + run->proof_bytes() : extent_tree::boundary(*run, i + 1);
    const auto lba = run->proof_lba(sectors_) + (start - run->proof_start()) / array_.block_size();
    // A logged pack can start in the middle of a shard. The fill covers
    // every shard of the proof interval.
    const auto& owner = logged ? *logged : array_;
    return owner.prepare_shard_hint(volume_, run->generation, lba, end - start, logged ? &array_ : nullptr, probe);
}

byte_buffer shora_fs::read_tree_blocks(std::uint64_t lba, std::size_t size) const
{
    byte_buffer bytes;
    if (size > run_bytes)
    {
        bytes.reserve(size);
    }
    while (size)
    {
        const auto length = std::min(size, run_bytes);
        auto part = array_.read_volume(volume_, lba, static_cast<std::uint32_t>(length / array_.block_size()));
        require(part.size() == length, errc::corrupt, "short tree extent read");
        tree_stats_.payload_read += length;
        if (size == length && bytes.empty())
        {
            return part;
        }
        bytes.insert(bytes.end(), part.begin(), part.end());
        size -= length;
        lba += length / array_.block_size();
    }
    return bytes;
}

byte_buffer shora_fs::read_tree(
    const inode& item,
    std::uint64_t first,
    std::uint64_t end,
    write_edge* edge,
    stripe_array::read_plan* plan
) const
{
    byte_buffer out;
    extent_tree tree{*this, item.info.ino};
    tree.edge = edge;
    stripe_array::pair_scan path{transaction_, 0};
    if (plan)
    {
        path.probe = &plan->files;
        tree.scan = &path;
        tree.plan = plan;
    }
    tree.visit(
        item.tree_root,
        first,
        end,
        [&](const extent& run)
        {
            const auto start = std::max(first, run.offset);
            const auto stop = std::min(end, run.end());
            const auto left = run.proof == none ? 0 : extent_tree::region(run, start);
            const auto right = run.proof == none ? 1 : extent_tree::region(run, stop - 1) + 1;
            auto bytes = tree.checked(run, tree.proofs(run, {}, right), left, right);
            if (start == first && stop == end && bytes.size() == end - first)
            {
                // Every byte belongs to this one verified interval. Reuse
                // the checked buffer rather than allocating a second copy.
                out = std::move(bytes);
                return;
            }
            out.resize(end - first);
            const auto from = extent_tree::boundary(run, left);
            std::ranges::copy(
                std::span(bytes).subspan(start - from, stop - start),
                std::span(out).subspan(start - first).begin()
            );
            if (edge && bytes.size() <= region_size)
            {
                *edge = {
                    transaction_,
                    run.proof_lba(sectors_) + (from - run.proof_start()) / array_.block_size(),
                    std::move(bytes)
                };
            }
        }
    );
    out.resize(end - first); // Also covers an entirely sparse request.
    return out;
}

// One inode of a logged edit. Cut all islands from the original mapping
// before inserting anything. A clipped last page keeps its physical CRC
// even when the recorded EOF subsequently grew.
std::uint32_t shora_fs::logged_tree(
    edit& tx,
    const inode& item,
    std::uint64_t clip,
    const std::map<std::uint64_t, std::uint64_t>& holes,
    std::span<const logged_append> pages,
    std::vector<extent>& added
) const
{
    const auto ino = item.info.ino;
    extent_tree tree{*this, ino};
    extent_tree prior{*this, ino};
    // Both walkers read the same immutable index. Only tree sees the
    // private AVL edits, which it checks before consulting the index.
    stripe_array::pair_scan scan{transaction_, (high_ + 31ULL) / 32};
    if (pages.size() > 1)
    {
        prior.scan = &scan;
        tree.scan = &scan;
        tree.original.emplace();
        tree.original_limit =
            array_.store_.install_.file ? paged_index::max_install_changes : paged_index::max_deferred_changes;
        prior.original.emplace();
    }
    auto head = item.tree_root;
    const auto begin = added.size();
    // Updating an entire singleton in its old logical slot changes no
    // ordering, heights, allocation totals or proof chains. In particular
    // a random permutation need not erase and rebuild every AVL path.
    if (!pages.empty() && holes.empty() && head != none && clip >= nodes_.at(ino).info.size)
    {
        for (const auto& piece : pages)
        {
            if (!piece.states.empty() || piece.bytes.size() != page)
            {
                break;
            }
            auto old = prior.overlap(head, piece.logical, piece.logical + page);
            if (!old || old->offset != piece.logical || old->length != piece.visible || old->proof != none)
            {
                break;
            }
            added.push_back(*old);
        }
        if (added.size() - begin == pages.size())
        {
            tx.logged_rewrites.insert(ino);
            for (std::size_t i = 0; i < pages.size(); ++i)
            {
                auto& run = added[begin + i];
                tx.retired_sectors[run.lba / zone_length_] += sectors_;
                run.lba = pages[i].lba;
                run.generation = array_.report_volume_zone(volume_, run.lba / zone_length_).generation;
                run.leading = run.trailing = 0;
                run.proof_shift = tree.shift(run);
                run.crc = crc32c(pages[i].bytes);
                tx.put_tree(ino, run);
            }
            return head;
        }
        added.resize(begin);
    }
    // A rewrite can cover part of an earlier punch. Remove the union
    // from the old tree, then insert only the surviving images.
    auto cuts = holes;
    for (const auto& piece : pages)
    {
        auto& end = cuts[piece.logical];
        end = std::max(end, piece.logical + piece.physical());
    }
    for (auto it = cuts.begin(); it != cuts.end();)
    {
        auto next = std::next(it);
        if (next != cuts.end() && next->first <= it->second)
        {
            it->second = std::max(it->second, next->second);
            cuts.erase(next);
        }
        else
        {
            ++it;
        }
    }
    // Probe the old root independently of rotations in the edit. A
    // single run may intersect several islands and the clipping point.
    std::vector<extent> replacements;
    std::uint64_t visited = 0;
    auto cut = [&](const extent& run, bool detached)
    {
        if (run.offset < visited)
        {
            return;
        }
        visited = run.end();
        // The cuts are disjoint. Only the immediate predecessor can
        // cross the start. A linear walk per run makes large packs quadratic.
        auto first = cuts.lower_bound(run.offset);
        if (first != cuts.begin() && std::prev(first)->second > run.offset)
        {
            --first;
        }
        auto pos = run.offset;
        const auto end = std::min(clip, run.end());
        auto source = tree.retire(run, tx, pos < end);
        // Retire releases the old mapping last. Its first surviving
        // piece can keep both the slot and the position in the tree.
        // Insert new images and the remaining pieces on one side.
        const extent* pivot = nullptr;
        auto keep = [&](std::uint64_t stop)
        {
            if (pos < stop)
            {
                extent part{pos, stop - pos, run.lba + (pos - run.offset) / array_.block_size(), run.generation};
                part.proof_shift = run.proof_shift;
                extent_tree::store(tx, part, tree.slice(run, source, part));
                if (!detached && !pivot && pages.size() > 1 && holes.empty())
                {
                    pivot = &replacements.emplace_back(part);
                }
                else
                {
                    added.push_back(part);
                }
            }
        };
        for (auto it = first; it != cuts.end() && it->first < end; ++it)
        {
            keep(it->first);
            pos = it->second;
        }
        keep(end);
        if (detached)
        {
            tree.dirty.erase(run.slot);
        }
        else
        {
            head = tree.erase(head, run.offset, pivot);
        }
    };
    // A long punch or suffix may retire the entire file. Bound writes
    // by the two boundary paths even though freeing still visits every
    // retired run. Six isolated page budgets cover a split and rejoin.
    auto remove = [&](std::uint64_t start, std::uint64_t stop)
    {
        bool detached = false;
        prior.visit(
            item.tree_root,
            start,
            stop,
            [&](const extent& run)
            {
                if (!detached && run.offset >= visited && stop - start >= 6 * page)
                {
                    head = tree.drop(head, start, stop);
                    detached = true;
                }
                cut(run, detached);
            }
        );
    };
    for (const auto& [start, stop] : cuts)
    {
        array_.store_.install_.check();
        if (start >= clip)
        {
            break;
        }
        remove(start, stop);
    }
    remove(clip, UINT64_MAX);
    for (const auto& piece : pages)
    {
        const auto length = std::min(piece.visible, item.info.size - piece.logical);
        extent run{
            piece.logical,
            length,
            piece.lba,
            array_.report_volume_zone(volume_, piece.lba / zone_length_).generation
        };
        // Sequential write-back can span many small tickets. Extend
        // the preceding mapping from its verified prefix states, just
        // as for an ordinary append. This replaces a single erase and
        // insert within the isolated page budget.
        run.proof_shift = tree.shift(run);
        extent_tree::states cuts{0};
        if (piece.states.empty() && pages.size() == 1 && holes.empty() && piece.logical && piece.logical == clip)
        {
            const auto prev = tree.overlap(head, clip - 1, clip);
            if (prev && prev->end() == clip && prev->length + piece.physical() <= max_run
                && prev->lba / zone_length_ == piece.lba / zone_length_ && prev->generation == run.generation
                && prev->lba + prev->physical() / array_.block_size() == piece.lba
                && prev->proof_shift == run.proof_shift && tree.extendible(*prev))
            {
                head = tree.erase(head, prev->offset);
                cuts = tree.retire(*prev, tx, prev->length + run.length > region_size).cuts;
                tx.logged_prefix_crc = cuts.back();
                run.offset = prev->offset;
                run.lba = prev->lba;
                run.length += prev->length;
            }
        }
        if (piece.states.empty())
        {
            extent_tree::extend(cuts, run, piece.logical, piece.bytes);
        }
        else
        {
            // The incoming states can span several WRITE frames or
            // begin inside one. Rebase on the accumulated run CRC.
            require(run.physical() == piece.physical(), errc::corrupt, "wrong direct extent size");
            std::uint32_t crc = 0;
            auto at = run.offset;
            for (const auto& [before, after] : piece.states)
            {
                crc = extent_tree::advance(crc ^ before, page) ^ after;
                at += page;
                if (at == extent_tree::boundary(run, cuts.size()))
                {
                    cuts.push_back(crc);
                }
            }
        }
        extent_tree::store(tx, run, cuts);
        added.push_back(run);
    }
    for (const auto& run : std::span(added).subspan(begin))
    {
        array_.store_.install_.check();
        head = tree.insert(head, run);
    }
    added.insert(added.end(), replacements.begin(), replacements.end());
    for (const auto& [slot, run] : tree.dirty)
    {
        // An AVL ascent visits ancestors even when neither their
        // links nor their height changes. Exclude byte-identical
        // records from both the key and radix visit limits.
        if (tree.unchanged(tx, run))
        {
            tx.logged_paths.insert(slot);
            continue;
        }
        tx.put_tree(ino, run);
    }
    return head;
}

// Every slot of the chain has to change along with a moved slice.
std::size_t shora_fs::proof_slots(const extent& run)
{
    if (run.proof == none)
    {
        return 0;
    }
    const auto cuts = extent_tree::region(run, run.proof_start() + run.proof_bytes() - 1);
    return (cuts + per_slot - 1) / per_slot;
}

// GC checked the expanded CRC. A slice must lose its margins before
// publication. Its old phase still has exactly the same interior cuts,
// even if realignment at the destination would need another slot.
void shora_fs::relocate_proofs(edit& tx, std::uint64_t ino, extent& run, std::span<const std::uint8_t> data) const
{
    const extent_tree tree{*this, ino};
    const auto shift = tree.shift(run);
    const bool required = run.sliced();
    if (!required && shift == run.proof_shift)
    {
        return;
    }
    if (run.proof == none)
    {
        run.leading = run.trailing = 0;
        run.proof_shift = shift;
        run.crc = crc32c(data);
        return;
    }
    std::vector<std::uint32_t> slots;
    tree.proofs(run, [&](auto slot) { slots.push_back(slot); });
    auto moved = run;
    moved.leading = moved.trailing = 0;
    moved.proof_shift = shift;
    auto count = extent_tree::region(moved, moved.end() - 1);
    require(slots.size() == proof_slots(run), errc::corrupt, "unexpected extent checkpoint count");
    if ((count + per_slot - 1) / per_slot != slots.size())
    {
        if (!required)
        {
            return;
        }
        moved.proof_shift = run.proof_shift;
        count = extent_tree::region(moved, moved.end() - 1);
    }
    extent_tree::states cuts{0};
    extent_tree::extend(cuts, moved, moved.offset, data);
    require(required || cuts.back() == run.crc, errc::corrupt, "relocation changed extent CRC");
    moved.crc = cuts.back();
    const auto before = tx.changes.size();
    for (std::size_t i = 0; i < slots.size(); ++i)
    {
        const auto next = i + 1 < slots.size() ? slots[i + 1] : none;
        const auto values = std::span(cuts).subspan(i * per_slot + 1, std::min(per_slot, count - i * per_slot));
        tx.put(slots[i], extent_tree::checkpoint(run.slot, next, values));
    }
    // All mandatory mapping edits are already present. Optional proofs
    // must not make a previously funded evacuation fail.
    if (!required && !array_.index_batch_fits(index_, tx.changes))
    {
        tx.changes.resize(before);
        for (auto slot : slots)
        {
            tx.modified.erase(slot);
        }
        return;
    }
    run = std::move(moved);
    tx.put_tree(ino, run);
}

void shora_fs::visit_range(
    const inode& item,
    std::uint64_t first,
    std::uint64_t end,
    const std::function<void(const extent&)>& visit,
    stripe_array::page_probe* probe
) const
{
    extent_tree tree{*this, item.info.ino};
    stripe_array::pair_scan path{transaction_, 0};
    if (probe)
    {
        path.probe = probe;
        tree.scan = &path;
    }
    tree.visit(item.tree_root, first, end, visit);
}

shora_fs::extent shora_fs::history_slice(
    std::uint64_t ino,
    const extent& run,
    std::uint64_t first,
    std::uint64_t end
) const
{
    extent part{
        first,
        std::min(end, run.end()) - first,
        run.lba + (first - run.offset) / array_.block_size(),
        run.generation,
        run.crc
    };
    if (part.physical() != run.physical())
    {
        extent_tree tree{*this, ino};
        auto source = tree.split_proofs(run, tree.proofs(run), true);
        part.proof_shift = run.proof_shift;
        part.crc = tree.slice(run, source, part).back();
    }
    return part;
}

// The old graph was validated on open. Only descend through changed
// links. Reuse the height and allocation of unchanged subtrees.
void shora_fs::check_logged_tree(
    const inode& item,
    stripe_array::pair_scan& scan,
    edit& tx,
    std::span<const std::uint8_t> pack,
    const std::function<const extent*(std::uint64_t)>& reference
) const
{
    extent_tree tree{*this, item.info.ino};
    tree.scan = &scan;

    struct subtree
    {
        unsigned height;
        std::uint64_t bytes;
    };

    auto check = [&](auto&& self, std::uint32_t slot, std::uint64_t first, std::uint64_t end, unsigned depth) -> subtree
    {
        if (!tx.modified.erase(slot) && !tx.logged_paths.erase(slot))
        {
            return {tree.height(slot), counts_->get(slot)};
        }
        array_.store_.install_.check();
        require(depth < max_height && !item.info.directory, errc::corrupt, "invalid logged tree");
        const auto run = tree.get(slot);
        require(run.offset >= first && run.end() <= end, errc::corrupt, "invalid logged interval");
        validate_extent(run, array_.report_volume_zone(volume_, run.lba / zone_length_));
        const auto cuts = tree.proofs(run, [&](auto proof) { tx.modified.erase(proof); });
        // Reconstruct every proof interval from the original WRITE
        // records, independently of the list used to create this run.
        // A cut can split a record or span several adjacent records.
        if (reference(run.offset))
        {
            const auto end_offset = run.offset + run.physical();
            auto at = run.offset;
            std::uint32_t crc = 0;
            for (std::size_t i = 1; i < cuts.size(); ++i)
            {
                const auto stop = run.proof == none ? end_offset : extent_tree::boundary(run, i);
                while (at < stop)
                {
                    const auto* source = reference(at);
                    require(
                        source && source->offset <= at && at < source->end(),
                        errc::corrupt,
                        "missing direct image"
                    );
                    const auto first_page = (at - source->offset) / page;
                    const auto next = std::min(stop, source->end());
                    const auto last_page = (next - source->offset) / page;
                    crc = extent_tree::advance(crc ^ source->prefixes.at(first_page), next - at)
                          ^ source->prefixes.at(last_page);
                    at = next;
                }
                require(crc == cuts[i], errc::corrupt, "invalid direct checksums");
            }
            require(at == end_offset, errc::corrupt, "short direct proof");
        }
        else if (run.lba < log_pack_.lba && log_pack_.lba - run.lba < run.physical() / array_.block_size())
        {
            const auto prefix = (log_pack_.lba - run.lba) * array_.block_size();
            const auto bytes = run.physical() - prefix;
            require(tx.logged_prefix_crc && bytes <= pack.size(), errc::corrupt, "invalid logged extension");
            extent_tree::states actual{0, *tx.logged_prefix_crc};
            extent_tree::extend(actual, run, run.offset + prefix, pack.first(bytes));
            const auto suffix = std::span(actual).subspan(1);
            require(
                cuts.size() > suffix.size() && std::ranges::equal(std::span(cuts).last(suffix.size()), suffix),
                errc::corrupt,
                "invalid extended checksums"
            );
            tx.logged_prefix_crc.reset();
        }
        else if (run.lba >= log_pack_.lba && run.lba - log_pack_.lba < pack.size() / array_.block_size())
        {
            const auto offset = (run.lba - log_pack_.lba) * array_.block_size();
            require(run.physical() <= pack.size() - offset, errc::corrupt, "logged run exceeds append");
            extent_tree::states actual{0};
            extent_tree::extend(actual, run, run.offset, pack.subspan(offset, run.physical()));
            require(actual == cuts, errc::corrupt, "invalid logged checksums");
        }
        const auto [left, left_bytes] = self(self, run.left, first, run.offset, depth + 1);
        const auto [right, right_bytes] = self(self, run.right, run.end(), end, depth + 1);
        require(
            left <= right + 1 && right <= left + 1 && run.height == 1 + std::max(left, right),
            errc::corrupt,
            "invalid logged AVL height"
        );
        const auto bytes = left_bytes + run.physical() + right_bytes;
        counts_->stage(slot, bytes);
        return {run.height, bytes};
    };
    check(check, item.tree_root, 0, item.info.size, 0);
}

void shora_fs::replace_tree(
    inode& item,
    std::uint64_t first,
    std::uint64_t end,
    std::uint64_t size,
    std::span<const append> plan,
    std::span<const std::uint8_t> payload,
    const attribute_change* attrs,
    std::size_t draining,
    write_edge* edge
)
{
    if (catalogue_ && first % page)
    {
        replace_edges(item, first, end, size, attrs);
        return;
    }
    edit tx(*this);
    const bool edges = catalogue_ && !plan.empty() && plan.front().logical != UINT64_MAX;
    if (catalogue_)
    {
        tx.remember(item.info);
        tx.displace(item, first, end, !plan.empty() && !edges);
    }
    // The credit belongs only to this edit. Failure leaves the window
    // and therefore its full reservation intact for a retry.
    require(draining <= tx.reserved, errc::corrupt, "invalid writeback credit");
    tx.reserved -= draining;
    const auto ino = item.info.ino;
    extent_tree tree{*this, ino};
    tree.edge = edge;
    auto head = item.tree_root;
    inode updated{item.info, item.slot, item.names, {}};
    updated.info.size = size;
    stamp_content(updated.info);
    if (attrs)
    {
        apply_attributes(updated.info, *attrs);
    }
    std::vector<extent> added;
    auto stage = [&](extent run, const extent_tree::states& cuts)
    {
        extent_tree::store(tx, run, cuts);
        updated.info.allocated += run.physical();
        added.push_back(run);
    };
    if (size == 0)
    {
        release_tree(item, tx);
        head = none;
        updated.info.allocated = 0;
    }
    // A packed plan may touch the same old record more than once. Cut
    // all its dirty subranges before retiring the slot, keeping every
    // intervening island mapped at its original physical address.
    const bool packed = !edges && !plan.empty() && plan.front().logical != UINT64_MAX;
    if (packed)
    {
        // One overwrite can add two retained edges. A 64-range edit of a
        // fragmented tree typically touches about 640 changed nodes and
        // 1024 original nodes. These are allocation hints, never limits.
        added.reserve(plan.size() * 3);
        tree.dirty.reserve(plan.size() * 10);
        if (stage_ && stage_->stats.cache_edits)
        {
            tree.original.emplace();
            tree.original->reserve(plan.size() * 16);
        }
    }
    // A prefix keeps its old key. Record only new starts in the unused
    // tail of the hint buffer. Publish the count only after the edit
    // succeeds, including on a retry with a narrower pack.
    auto& hints = forecast_ ? *forecast_ : gc_hints_;
    auto retained = hints.retained;
    const auto remember = [&](const extent& part)
    {
        if (retained == evacuation_hints::fragment_limit || hints.pending.size() + retained == evacuation_hints::limit
            || part.lba / zone_length_ != hints.source || part.generation != hints.generation)
        {
            return;
        }
        if (hints.fragments.empty())
        {
            try
            {
                hints.fragments.resize(evacuation_hints::fragment_limit);
            }
            catch (const std::bad_alloc&)
            {
                // A missing key only costs discovery. Never fail a
                // write to allocate an optional planning hint.
                return;
            }
        }
        hints.fragments[retained++] = {ino, part.offset};
    };
    const bool tracking = draining && hints.source != SIZE_MAX && staged_collection();
    const auto count_ranges = packed ? plan.size() : 1;
    for (std::size_t i = 0; i < count_ranges; ++i)
    {
        const auto from = packed ? plan[i].logical : first;
        const auto to = packed ? from + plan[i].bytes.size() : end;
        while (auto run = tree.overlap(head, from, to))
        {
            head = tree.erase(head, run->offset);
            updated.info.allocated -= run->physical();
            auto source = tree.retire(*run, tx, run->offset < from || run->end() > to);
            auto pos = run->offset;
            auto keep = [&](std::uint64_t stop)
            {
                if (pos < stop)
                {
                    extent part{pos, stop - pos, run->lba + (pos - run->offset) / array_.block_size(), run->generation};
                    part.proof_shift = run->proof_shift;
                    const auto cuts = tree.slice(*run, source, part);
                    stage(part, cuts);
                    if (tracking && pos != run->offset)
                    {
                        remember(part);
                    }
                }
            };
            keep(from);
            pos = to;
            for (std::size_t j = i + 1; j < count_ranges && plan[j].logical < run->end(); ++j)
            {
                keep(plan[j].logical);
                pos = plan[j].logical + plan[j].bytes.size();
            }
            keep(run->end());
        }
    }

    // Merge consecutive device-sized pieces into a single checksum tree
    // record. A previous sequential append can be extended from its CRC.
    struct pending_proof
    {
        std::uint64_t lba, generation;
        std::size_t pages;
    };

    std::vector<pending_proof> pending;
    std::vector<std::uint32_t> checksums;
    if (split_.enabled())
    {
        pending.reserve(plan.size());
        checksums.reserve(payload.size() / page);
    }
    const auto incoming = added.size();
    // A hole punch may replace a wide range with just its final partial
    // page. Ordinary contiguous writes fill the whole replacement range.
    const auto start = end - payload.size();
    auto offset = start;
    for (std::size_t i = 0; i < plan.size();)
    {
        const auto& piece = plan[i];
        if (packed || edges)
        {
            offset = piece.logical;
        }
        const auto lba = piece.lba;
        const auto zone = lba / zone_length_;
        auto count = plan[i++].bytes.size();
        while (!edges && !packed && i < plan.size() && count + plan[i].bytes.size() <= max_run
               && plan[i].lba == lba + count / array_.block_size() && plan[i].lba / zone_length_ == zone)
        {
            count += plan[i++].bytes.size();
        }
        const auto& tail = plan[i - 1];
        const auto padding = tail.visible < tail.bytes.size() ? tail.bytes.size() - tail.visible : 0;
        extent run{
            offset,
            std::min<std::uint64_t>(count - padding, size - offset),
            lba,
            array_.report_volume_zone(volume_, zone).generation
        };
        run.proof_shift = tree.shift(run);
        extent_tree::states cuts{0};
        if (!packed && !edges && offset == first && first && count < max_run)
        {
            auto prev = tree.overlap(head, first - 1, first);
            if (prev && prev->end() == first && prev->length + count <= max_run && prev->lba / zone_length_ == zone
                && prev->lba + prev->physical() / array_.block_size() == lba && prev->generation == run.generation
                && prev->proof_shift == run.proof_shift && tree.extendible(*prev))
            {
                head = tree.erase(head, prev->offset);
                updated.info.allocated -= prev->physical();
                cuts = tree.retire(*prev, tx, prev->length + run.length > region_size).cuts;
                run.offset = prev->offset;
                run.lba = prev->lba;
                run.length += prev->length;
            }
        }
        const auto data = packed || edges ? piece.bytes : payload.subspan(offset - start, count);
        const auto before = checksums.size();
        if (split_.enabled())
        {
            // Use the incoming physical address, even when a prior extent
            // is kept as a prefix of this larger mapping.
            pending.push_back({lba, run.generation, count / page});
            checksums.resize(before + count / page);
        }
        extent_tree::extend(cuts, run, offset, data, std::span(checksums).subspan(before));
        stage(run, cuts);
        offset += count;
    }
    for (const auto& run : added)
    {
        head = tree.insert(head, run);
    }
    // Lookups during rotations use the hash table. Freeze its contents
    // before taking pointers, then restore ascending slot order for the
    // exact same publication sequence as the ordered overlay.
    std::vector<const extent*> order;
    order.reserve(tree.dirty.size());
    for (const auto& run : tree.dirty | std::views::values)
    {
        if (tree.unchanged(tx, run))
        {
            ++tree_stats_.unchanged_nodes;
            continue;
        }
        order.push_back(&run);
    }
    std::ranges::sort(order, {}, &extent::slot);
    if (packed)
    {
        // Two half-slots per record, plus inode and attributes.
        tx.changes.reserve(tx.changes.size() + 2 * (order.size() + 2));
    }
    for (const auto* run : order)
    {
        tx.put_tree(ino, *run);
    }
    tx.put_inode(updated, next_slot(ino), head);
    if (append_limit_ > run_bytes && plan.size() > 1 && payload.size() <= append_limit_
        && plan.front().lba / zone_length_ == plan.back().lba / zone_length_)
    {
        const append combined{plan.front().lba, payload};
        const bool group = draining && !packed && first == item.info.size && payload.size() <= append_window_;
        // Only a multi-range staging publication carries this hint. A
        // short prefix trimmed to one range takes the usual path below.
        tx.packed_writeback = packed && draining;
        tx.publish(std::span(&combined, 1), group);
    }
    else
    {
        tx.publish(plan);
    }
    if (counts_)
    {
        // A drained native ZERO_RANGE can change the shape too. Include
        // ancestors even when their encoded pointers did not change.
        auto refresh = [&](auto&& self, std::uint32_t slot) -> void
        {
            if (auto it = tree.dirty.find(slot); it != tree.dirty.end())
            {
                const auto& run = it->second;
                self(self, run.left);
                self(self, run.right);
                counts_->set(slot, counts_->get(run.left) + run.physical() + counts_->get(run.right));
            }
        };
        refresh(refresh, head);
    }
    hints.retained = retained;
    auto hint = checksums.begin();
    for (const auto& part : pending)
    {
        for (std::size_t i = 0; i < part.pages; ++i)
        {
            split_.put(part.lba / sectors_ + i, part.generation, *hint++);
        }
    }
    for (const auto& run : added)
    {
        account(run, true);
    }
    item.info = std::move(updated.info);
    item.tree_root = head;
    changed(item);
    if (draining && recent_writes_)
    {
        remember_writes(ino, first, std::span(added).subspan(incoming), payload);
    }
}
} // namespace tau::shora
