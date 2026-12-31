#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
shora_fs::verification shora_fs::verify_file(
    stripe_array& array,
    const std::string& volume,
    const std::string& path,
    const verification_sink& sink,
    std::size_t max_plan_bytes
)
{
    require(
        sink.begin && sink.accept && !path.empty() && path.front() == '/',
        errc::invalid,
        "expected absolute file path"
    );
    auto lease = array.acquire_volume(volume);
    ordered_reads reads;
    reads.bands = array.offline_volume_bands(volume);
    using segment = ordered_reads::segment;
    auto& plan = reads.plan;
    const auto overhead = reads.bands.capacity() * sizeof(std::uint32_t);
    require(max_plan_bytes >= overhead && max_plan_bytes <= 384_MiB, errc::bounds, "invalid verification plan budget");
    reads.limit = (max_plan_bytes - overhead) / sizeof(segment);
    // Reserve once so vector growth cannot temporarily double the budget.
    plan.reserve(reads.limit);
    require(plan.capacity() <= reads.limit, errc::resource, "verification plan allocation exceeds budget");

    fsck_scan scan;
    scan.ordered = &reads;
    shora_fs checked(array, volume, mode::check, 0, 3, lease, &scan);
    require(!scan.report.planned, errc::corrupt, "filesystem metadata requires repair");
    std::uint64_t parent = root;
    file target;
    for (std::size_t start = 1;;)
    {
        const auto slash = path.find('/', start);
        const auto part = path.substr(start, slash - start);
        require(valid_name(part), errc::invalid, "invalid path component");
        const auto child = require_value(checked.lookup(part, parent), errc::invalid, "missing verification target");
        require(child.directory == (slash != std::string::npos), errc::invalid, "path is not a regular file");
        if (slash == std::string::npos)
        {
            target = child;
            break;
        }
        start = slash + 1;
        parent = child.ino;
    }

    verification result;
    result.transaction = scan.report.transaction;
    result.extents = scan.report.extents;
    result.segments = plan.size();
    result.live_bytes = scan.report.data_bytes;
    result.plan_bytes = overhead + plan.size() * sizeof(segment);
    const auto sector = array.block_size();
    auto aligned = [](const segment& piece) { return (piece.length + page - 1) / page * page; };
    auto coverage = [&](const segment& piece)
    { return aligned(piece) + (std::uint64_t{piece.leading} + piece.trailing) * page; };
    auto jumps = [&]()
    {
        std::uint64_t count = 0;
        for (std::size_t i = 1; i < plan.size(); ++i)
        {
            const auto& previous = plan[i - 1];
            const auto end = previous.lba + coverage(previous) / sector;
            count += previous.band != plan[i].band || plan[i].lba < end || plan[i].lba - end > 64_KiB / sector;
        }
        return count;
    };
    result.logical_jumps = jumps();
    std::sort(
        plan.begin(),
        plan.end(),
        [](const segment& a, const segment& b) { return a.band == b.band ? a.lba < b.lba : a.band < b.band; }
    );
    result.ordered_jumps = jumps();
    sink.begin(target);
    std::uint64_t checked_bytes = 0;
    std::uint64_t delivered = 0;
    for (std::size_t i = 0; i < plan.size();)
    {
        const auto first = i;
        const auto start = plan[i].lba;
        const auto zone = start / checked.zone_length_;
        auto end = start + coverage(plan[i]) / sector;
        ++i;
        // Coalesce short gaps inside a zone, capping read amplification
        // at 25 percent of live bytes per window. Never cross a zone.
        std::uint64_t gaps = 0;
        while (i < plan.size() && plan[i].lba / checked.zone_length_ == zone)
        {
            const auto& next = plan[i];
            // Mapped pages were checked for disjoint ownership on open.
            // Neighbouring slices can share some or all proof bytes.
            const auto gap = next.lba > end ? next.lba - end : 0;
            const auto stop = std::max(end, next.lba + coverage(next) / sector);
            if (gap > 64_KiB / sector || stop - start > 8_MiB / sector || (gaps + gap) * 5 > stop - start)
            {
                break;
            }
            end = stop;
            gaps += gap;
            ++i;
        }
        const auto window = checked.read_tree_blocks(start, (end - start) * sector);
        ++result.windows;
        result.read_bytes += window.size();
        for (auto j = first; j < i; ++j)
        {
            const auto& piece = plan[j];
            const auto bytes = std::span(window).subspan((piece.lba - start) * sector, coverage(piece));
            // The first interval starts at zero. Each later interval
            // continues its predecessor. The final one ends at run.crc.
            require(
                extend_crc32c(piece.before, bytes) == piece.after,
                errc::corrupt,
                "offline extent checksum mismatch"
            );
            checked_bytes += aligned(piece);
            if (piece.ino == target.ino)
            {
                sink.accept(piece.offset, bytes.subspan(piece.leading * page, piece.length));
                delivered += aligned(piece);
            }
        }
    }
    require(
        checked_bytes == result.live_bytes && delivered == target.allocated,
        errc::corrupt,
        "incomplete offline verification"
    );
    require(!array.read_stats().degraded, errc::corrupt, "offline verification used a reconstructed shard");
    return result;
}
} // namespace tau::shora
