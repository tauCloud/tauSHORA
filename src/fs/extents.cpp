#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>
#include <ranges>

namespace tau::shora
{
byte_buffer shora_fs::fetch(const extent& run) const
{
    auto zone = array_.report_volume_zone(volume_, run.lba / zone_length_);
    auto sectors = static_cast<std::uint32_t>(run.physical() / array_.block_size());
    require(
        run.lba % sectors_ == 0 && zone.generation == run.generation && run.lba >= zone.start && run.lba < zone.wp
            && sectors <= zone.wp - run.lba && run.lba - zone.start < zone.capacity
            && sectors <= zone.capacity - (run.lba - zone.start),
        errc::corrupt,
        "invalid or stale physical extent"
    );
    auto bytes = array_.read_volume(volume_, run.lba, sectors);
    require(bytes.size() == run.physical() && crc32c(bytes) == run.crc, errc::corrupt, "bad extent checksum");
    return bytes;
}

byte_buffer shora_fs::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    const auto& item = nodes_.at(ino);
    if (!length || offset >= item.info.size)
    {
        return {};
    }
    const auto end = offset + std::min<std::uint64_t>(length, item.info.size - offset);
    byte_buffer out(end - offset);
    auto it = item.data.upper_bound(offset);
    if (it != item.data.begin())
    {
        --it;
    }
    for (; it != item.data.end() && it->first < end; ++it)
    {
        const auto& run = it->second;
        if (run.end() <= offset)
        {
            continue;
        }
        auto bytes = fetch(run);
        const auto start = std::max(offset, run.offset);
        const auto count = std::min(end, run.end()) - start;
        std::ranges::copy(
            std::span(bytes).subspan(start - run.offset, count),
            std::span(out).subspan(start - offset).begin()
        );
    }
    return out;
}

void shora_fs::replace(
    inode& item,
    std::uint64_t first,
    std::uint64_t end,
    std::uint64_t size,
    std::span<const append> plan
)
{
    edit tx(*this);
    const auto ino = item.info.ino;
    auto begin = item.data.lower_bound(first);
    auto after = item.data.lower_bound(end);
    auto allocated = item.info.allocated;
    runs added;
    auto stage = [&](extent run)
    {
        allocated += run.physical();
        run.slot = tx.allocate();
        added.emplace(run.offset, run);
    };
    bool merge = false;
    if (begin != item.data.begin() && first != end)
    {
        const auto& last = std::prev(begin)->second;
        merge = !plan.empty() && last.end() == first && last.length + plan.front().bytes.size() <= run_bytes
                && last.lba + last.physical() / array_.block_size() == plan.front().lba
                && last.lba / zone_length_ == plan.front().lba / zone_length_;
        if (last.end() > first || merge)
        {
            --begin;
        }
    }
    for (auto it = begin; it != after; ++it)
    {
        tx.released.push_back(it->second.slot);
        allocated -= it->second.physical();
    }
    if (begin != after)
    {
        const auto& left = begin->second;
        if (left.offset < first && !merge)
        {
            auto prefix = left;
            prefix.length = first - left.offset;
            if (prefix.physical() != left.physical())
            {
                auto bytes = fetch(left);
                prefix.crc = crc32c(std::span(bytes).first(prefix.physical()));
            }
            stage(prefix);
        }
        const auto& right = std::prev(after)->second;
        if (right.end() > end)
        {
            auto bytes = fetch(right);
            const auto skip = end - right.offset;
            stage(
                {end,
                 right.end() - end,
                 right.lba + skip / array_.block_size(),
                 right.generation,
                 crc32c(std::span(bytes).subspan(skip))}
            );
        }
    }
    auto offset = first;
    for (const auto& piece : plan)
    {
        const auto n = std::min<std::uint64_t>(piece.bytes.size(), size - offset);
        if (merge)
        {
            auto run = begin->second;
            // The prefix ends on a page boundary. Extending its stored CRC
            // avoids rereading the growing run on every sequential append.
            run.length += n;
            run.crc = extend_crc32c(run.crc, piece.bytes);
            stage(run);
            merge = false;
        }
        else
        {
            auto zone = array_.report_volume_zone(volume_, piece.lba / zone_length_);
            stage({offset, n, piece.lba, zone.generation, crc32c(piece.bytes)});
        }
        offset += piece.bytes.size();
    }

    // Splice one range. The old suffix is immutable and already linked.
    auto link = after == item.data.end() ? none : after->second.slot;
    for (const auto& run : added | std::views::values | std::views::reverse)
    {
        tx.put_extent(ino, run, link);
        link = run.slot;
    }
    if (begin != item.data.begin())
    {
        if (begin != after || !added.empty())
        {
            tx.put_extent(ino, std::prev(begin)->second, link);
        }
        link = first_run(item);
    }
    inode updated{item.info, item.slot, item.names, {}};
    updated.info.size = size;
    updated.info.allocated = allocated;
    tx.put_inode(updated, next_slot(ino), link);
    tx.publish(plan);
    item.data.erase(begin, after);
    item.data.merge(added);
    item.info = std::move(updated.info);
}

void shora_fs::truncate(std::uint64_t ino, std::uint64_t size)
{
    require(writable_, errc::read_only, "read-only filesystem");
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    require(size <= INT64_MAX, errc::bounds, "file offset overflow");
    auto& item = nodes_.at(ino);
    if (size != item.info.size)
    {
        // The clipped final page may still contain old media bytes. Only its
        // explicit visible length is readable, even after a sparse extension.
        replace(item, size, UINT64_MAX, size, {});
    }
}

void shora_fs::write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require(writable_, errc::read_only, "read-only filesystem");
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    require(offset <= INT64_MAX && bytes.size() <= INT64_MAX - offset, errc::bounds, "file offset overflow");
    if (bytes.empty())
    {
        return;
    }
    auto& item = nodes_.at(ino);
    const auto first = offset / page * page;
    const auto last = offset + bytes.size();
    const auto end = (last + page - 1) / page * page;
    byte_buffer aligned;
    if (first != offset || last != end)
    {
        aligned.resize(end - first);
        auto prefix = read(ino, first, offset - first);
        auto suffix = read(ino, last, end - last);
        std::ranges::copy(prefix, aligned.begin());
        std::ranges::copy(bytes, std::span(aligned).subspan(offset - first).begin());
        std::ranges::copy(suffix, std::span(aligned).subspan(last - first).begin());
        bytes = aligned;
    }
    // All physical placement and metadata slots are checked before appending.
    std::vector<append> plan;
    // Only skip zones already full on entry. Preflight may fail and a
    // planned append must not advance this cursor until it actually lands.
    for (auto i = cursor_; i < zone_count_ && !bytes.empty(); ++i)
    {
        const auto zone = array_.report_volume_zone(volume_, i);
        if (i == cursor_ && zone.wp == zone.start + zone.capacity)
        {
            ++cursor_;
        }
        auto pos = zone.wp;
        while (!bytes.empty() && pos < zone.start + zone.capacity)
        {
            const auto n = std::min<std::uint64_t>(
                {bytes.size(), run_bytes, (zone.start + zone.capacity - pos) * array_.block_size()}
            );
            plan.push_back({pos, bytes.first(n)});
            pos += n / array_.block_size();
            bytes = bytes.subspan(n);
        }
    }
    require(bytes.empty(), errc::no_space, "no free data blocks");
    replace(item, first, end, std::max(item.info.size, last), plan);
}
} // namespace tau::shora
