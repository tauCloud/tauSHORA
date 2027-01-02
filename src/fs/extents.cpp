#include <tau/shora/fs/shora_fs.hpp>
#include "../array/read_plan.hpp"

#include <algorithm>
#include <ranges>

namespace tau::shora
{
void shora_fs::extent::extend(std::span<const std::uint8_t> bytes)
{
    // A run that outgrew the proof budget can still extend its full CRC.
    if (prefixes.empty() && bytes.size() != physical())
    {
        crc = extend_crc32c(crc, bytes);
        return;
    }
    prefixes.reserve(physical() / page + 1);
    if (prefixes.empty())
    {
        prefixes.push_back(0);
    }
    while (!bytes.empty())
    {
        prefixes.push_back(extend_crc32c(prefixes.back(), bytes.first(page)));
        bytes = bytes.subspan(page);
    }
    crc = prefixes.back();
}

shora_fs::extent shora_fs::extent::slice(std::uint64_t skip, std::uint64_t size, std::uint32_t sectors) const
{
    extent result{offset + skip, size, lba + skip / page * sectors, generation};
    const auto start = skip / page;
    const auto count = result.physical() / page;
    const auto part = std::span(prefixes).subspan(start, count + 1);
    result.prefixes.assign(part.begin(), part.end());
    if (part.front())
    {
        // A suffix starts with a nonzero prefix state. Normalize that CRC
        // contribution at each boundary to keep the same format-2 CRCs.
        static constexpr std::array<std::uint8_t, page> zeros{};
        auto from = part.front();
        std::uint32_t empty = 0;
        result.prefixes.front() = 0;
        for (auto& crc : std::span(result.prefixes).subspan(1))
        {
            from = extend_crc32c(from, zeros);
            empty = extend_crc32c(empty, zeros);
            crc ^= from ^ empty;
        }
    }
    result.crc = result.prefixes.back();
    return result;
}

void shora_fs::admit_proofs(extent& run, std::size_t& used) const
{
    const auto bytes = run.prefixes.capacity() * sizeof(std::uint32_t);
    if (bytes > proof_limit - used)
    {
        std::vector<std::uint32_t>().swap(run.prefixes);
    }
    else
    {
        used += bytes;
    }
}

byte_buffer shora_fs::fetch(const extent& run) const
{
    return fetch_range(run, 0, run.physical());
}

void shora_fs::validate_extent(const extent& run, const stripe_zone_report& zone) const
{
    const auto sectors = run.proof_bytes() / array_.block_size();
    const auto first = run.proof_lba(sectors_);
    require(
        run.lba % sectors_ == 0 && zone.generation == run.generation && first <= run.lba && first >= zone.start
            && first < zone.wp && sectors <= zone.wp - first && first - zone.start < zone.capacity
            && sectors <= zone.capacity - (first - zone.start),
        errc::corrupt,
        "invalid or stale physical extent"
    );
}

byte_buffer shora_fs::fetch_range(
    const extent& run,
    std::size_t first,
    std::size_t size,
    stripe_array::read_plan* plan
) const
{
    validate_extent(run, array_.report_volume_zone(volume_, run.lba / zone_length_));
    const auto lba = run.lba + first / array_.block_size();
    auto bytes = plan ? plan->read(array_, volume_, lba, size)
                      : array_.read_volume(volume_, lba, static_cast<std::uint32_t>(size / array_.block_size()));
    const bool full = first == 0 && size == run.physical();
    const auto initial = full ? 0 : run.prefixes.at(first / page);
    const auto expected = full ? run.crc : run.prefixes.at((first + size) / page);
    require(bytes.size() == size && extend_crc32c(initial, bytes) == expected, errc::corrupt, "bad extent checksum");
    return bytes;
}

byte_buffer shora_fs::uncached(std::uint64_t ino, std::uint64_t offset, std::size_t length, write_edge* edge) const
{
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    const auto& item = nodes_.at(ino);
    if (!length || offset >= item.info.size)
    {
        return {};
    }
    const auto end = offset + std::min<std::uint64_t>(length, item.info.size - offset);
    if (format_version() >= 3)
    {
        return read_tree(item, offset, end, edge);
    }
    byte_buffer out(end - offset);
    auto it = item.extents().upper_bound(offset);
    if (it != item.extents().begin())
    {
        --it;
    }
    for (; it != item.extents().end() && it->first < end; ++it)
    {
        const auto& run = it->second;
        if (run.end() <= offset)
        {
            continue;
        }
        const auto start = std::max(offset, run.offset);
        const auto count = std::min(end, run.end()) - start;
        const auto first = run.prefixes.empty() ? 0 : (start - run.offset) / page * page;
        const auto limit =
            run.prefixes.empty() ? run.physical() : (start - run.offset + count + page - 1) / page * page;
        auto bytes = fetch_range(run, first, limit - first);
        std::ranges::copy(
            std::span(bytes).subspan(start - run.offset - first, count),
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
    std::span<const append> plan,
    std::span<const std::uint8_t> payload,
    std::size_t draining,
    write_edge* edge
)
{
    if (format_version() >= 3)
    {
        replace_tree(item, first, end, size, plan, payload, nullptr, draining, edge);
        return;
    }
    edit tx(*this);
    const auto ino = item.info.ino;
    auto& records = item.edit_extents();
    auto begin = records.lower_bound(first);
    auto after = records.lower_bound(end);
    auto allocated = item.info.allocated;
    runs added;
    auto budget = proof_bytes_;
    auto stage = [&](extent run)
    {
        allocated += run.physical();
        run.slot = tx.allocate();
        admit_proofs(run, budget);
        added.emplace(run.offset, std::move(run));
    };
    bool merge = false;
    if (begin != records.begin() && first != end)
    {
        const auto& last = std::prev(begin)->second;
        merge = !plan.empty() && plan.front().logical == UINT64_MAX && payload.size() == end - first
                && last.end() == first && last.length + plan.front().bytes.size() <= run_bytes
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
            const auto size = first - left.offset;
            if (!left.prefixes.empty())
            {
                stage(left.slice(0, size, sectors_));
            }
            else
            {
                extent prefix{left.offset, size, left.lba, left.generation, left.crc};
                if (prefix.physical() != left.physical())
                {
                    auto bytes = fetch(left);
                    prefix.extend(std::span(bytes).first(prefix.physical()));
                }
                stage(std::move(prefix));
            }
        }
        const auto& right = std::prev(after)->second;
        if (right.end() > end)
        {
            const auto skip = end - right.offset;
            if (!right.prefixes.empty())
            {
                stage(right.slice(skip, right.end() - end, sectors_));
            }
            else
            {
                auto bytes = fetch(right);
                extent suffix{end, right.end() - end, right.lba + skip / array_.block_size(), right.generation};
                suffix.extend(std::span(bytes).subspan(skip));
                stage(std::move(suffix));
            }
        }
    }
    // A hole punch only supplies the surviving page at the right edge.
    auto offset = plan.empty() || plan.front().logical != UINT64_MAX ? first : end - payload.size();
    for (const auto& piece : plan)
    {
        // A packed publication has one sequential physical range, with
        // gaps in the logical addresses. Keep those bytes mapped in place.
        if (piece.logical != UINT64_MAX && piece.logical != offset)
        {
            require(offset < piece.logical, errc::invalid, "overlapping packed ranges");
            auto it = std::prev(records.upper_bound(offset));
            while (offset < piece.logical)
            {
                const auto& old = it->second;
                const auto stop = std::min(piece.logical, old.end());
                stage(old.slice(offset - old.offset, stop - offset, sectors_));
                offset = stop;
                ++it;
            }
        }
        const auto n = std::min<std::uint64_t>(piece.bytes.size(), size - offset);
        if (merge)
        {
            auto run = begin->second;
            // The prefix ends on a page boundary. Extending its stored CRC
            // avoids rereading the growing run on every sequential append.
            run.length += n;
            run.extend(piece.bytes);
            stage(std::move(run));
            merge = false;
        }
        else
        {
            auto zone = array_.report_volume_zone(volume_, piece.lba / zone_length_);
            extent run{offset, n, piece.lba, zone.generation};
            run.extend(piece.bytes);
            stage(std::move(run));
        }
        offset += piece.bytes.size();
    }

    // Splice one range. The old suffix is immutable and already linked.
    auto link = after == records.end() ? none : after->second.slot;
    for (const auto& run : added | std::views::values | std::views::reverse)
    {
        tx.put_extent(ino, run, link);
        link = run.slot;
    }
    if (begin != records.begin())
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
    stamp_content(updated.info);
    tx.put_inode(updated, next_slot(ino), link);
    // Keep 1 MiB checksum extents, but publish an aligned window as one
    // ordered run when place() did not have to change zones.
    if (append_limit_ > run_bytes && plan.size() > 1 && payload.size() <= append_limit_
        && plan.front().lba / zone_length_ == plan.back().lba / zone_length_)
    {
        const append combined{plan.front().lba, payload};
        tx.publish(std::span(&combined, 1));
    }
    else
    {
        tx.publish(plan);
    }
    for (auto it = begin; it != after; ++it)
    {
        account(it->second, false);
    }
    for (const auto& run : added | std::views::values)
    {
        account(run, true);
    }
    records.erase(begin, after);
    records.merge(added);
    item.info = std::move(updated.info);
    changed(item);
}

void shora_fs::truncate(std::uint64_t ino, std::uint64_t size)
{
    require_writable();
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    require(size <= INT64_MAX, errc::bounds, "file offset overflow");
    drain_append();
    auto& item = nodes_.at(ino);
    if (size != item.info.size)
    {
        drain_staged(ino);
        // The clipped final page may still contain old media bytes. Only its
        // explicit visible length is readable, even after a sparse extension.
        replace(item, size, UINT64_MAX, size, {}, {});
    }
}

void shora_fs::punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length)
{
    require_writable();
    require(length, errc::invalid, "empty punch");
    require(offset <= INT64_MAX && length <= INT64_MAX - offset, errc::bounds, "file offset overflow");
    const auto data = seek(ino, offset, seek_target::data);
    if (!data || *data >= offset + length)
    {
        return;
    }
    drain_append();
    drain_staged(ino);
    auto& item = nodes_.at(ino);
    const auto last = std::min(offset + length, item.info.size);
    if (catalogue_)
    {
        replace_edges(item, offset, last, item.info.size, nullptr);
        return;
    }
    const auto end = (last + page - 1) / page * page;
    // A left prefix can keep its physical page with a shorter visible
    // length, as in truncate. A suffix must start on a page boundary.
    // Publish its checked bytes and the entire gap in the same edit.
    if (last != end && seek(ino, last, seek_target::data).value_or(UINT64_MAX) < end)
    {
        const auto start = end - page;
        auto edge = uncached(ino, start, page);
        edge.resize(page);
        const auto first = std::max(offset, start);
        std::ranges::fill(std::span(edge).subspan(first - start, last - first), 0);
        if (!can_defer_bytes(page))
        {
            drain_staged();
        }
        const auto plan = place(edge, stream::hot);
        replace(item, std::min(start, offset), end, item.info.size, plan, edge);
        return;
    }
    replace(item, offset, end, item.info.size, {}, {});
}

void shora_fs::zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size)
{
    require_writable();
    require(length, errc::invalid, "empty zero range");
    require(offset <= INT64_MAX && length <= INT64_MAX - offset, errc::bounds, "file offset overflow");
    const auto info = require_value(stat(ino), errc::invalid, "missing inode");
    require(!info.directory, errc::invalid, "not a regular file");
    // ZERO_RANGE allocates even over holes. Bound the payload of this
    // single edit and never claim an allocation hidden beyond EOF.
    require(!keep_size || offset + length <= info.size, errc::unsupported, "allocation beyond EOF");
    require(length <= 8_MiB, errc::unsupported, "zero range exceeds one write window");
    drain_append();
    drain_staged();
    write_through(ino, offset, byte_buffer(length));
}

std::size_t shora_fs::copy_range(
    std::uint64_t source,
    std::uint64_t from,
    std::uint64_t dest,
    std::uint64_t to,
    std::size_t length
)
{
    require_writable();
    const auto input = require_value(stat(source), errc::invalid, "missing source");
    const auto output = require_value(stat(dest), errc::invalid, "missing destination");
    require(!input.directory && !output.directory, errc::invalid, "not a regular file");
    require(from <= INT64_MAX && to <= INT64_MAX, errc::bounds, "file offset overflow");
    if (from >= input.size || !length)
    {
        return 0;
    }
    const auto count = std::min<std::uint64_t>(length, input.size - from);
    require(count <= INT64_MAX - to, errc::bounds, "file offset overflow");
    require(source != dest || std::max(from, to) - std::min(from, to) >= count, errc::invalid, "overlapping copy");
    // One bounded read and one ordinary write, so a long copy joins the
    // same write windows as a program copying the bytes itself.
    const auto bytes = read(source, from, std::min(count, run_bytes));
    write(dest, to, bytes);
    return bytes.size();
}

std::size_t shora_fs::bucket(std::uint64_t ino, std::uint64_t region) const
{
    return (ino * 0x9e3779b97f4a7c15ULL + region) % history_.size();
}

bool shora_fs::recent(std::uint64_t ino, std::uint64_t region) const
{
    const auto& h = history_[bucket(ino, region)];
    return h.ino == ino && h.region == region && clock_ - h.stamp <= (h.repeated ? 512U : 128U);
}

void shora_fs::write_through(
    std::uint64_t ino,
    std::uint64_t offset,
    std::span<const std::uint8_t> bytes,
    std::size_t draining
)
{
    require_writable();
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
    write_edge edge;
    if (first != offset || last != end)
    {
        aligned.resize(end - first);
        auto prefix = uncached(ino, first, offset - first, &edge);
        auto suffix = uncached(ino, last, end - last, &edge);
        std::ranges::copy(prefix, aligned.begin());
        std::ranges::copy(bytes, std::span(aligned).subspan(offset - first).begin());
        std::ranges::copy(suffix, std::span(aligned).subspan(last - first).begin());
        bytes = aligned;
    }
    // A single overwrite of long-idle data is a weak signal. Look for
    // recent writes to the same inode and logical 64 KiB region.
    bool overwrite;
    if (format_version() >= 3)
    {
        overwrite = tree_overlaps(item, first, end);
    }
    else
    {
        const auto& records = item.extents();
        auto it = records.lower_bound(first);
        overwrite =
            (it != records.end() && it->first < end) || (it != records.begin() && std::prev(it)->second.end() > first);
    }
    const auto last_region = (end - 1) / region_size;
    const auto start_region =
        std::max(first / region_size, last_region + 1 - std::min<std::uint64_t>(history_.size(), last_region + 1));
    bool hot = false;
    for (auto i = start_region; overwrite && i <= last_region && !hot; ++i)
    {
        hot = recent(ino, i);
    }
    const auto kind = hot ? stream::hot : stream::cold;
    auto plan = place(bytes, kind);
    if (catalogue_ && last != end)
    {
        // A write inside a clipped prefix need not allocate its sparse suffix.
        const auto visible = std::min(end, std::max(last, tree_end(item, end - page)));
        plan.back().visible = plan.back().bytes.size() - (end - visible);
    }
    auto* interval = edge.bytes.empty() ? nullptr : &edge;
    replace(item, first, end, std::max(item.info.size, last), plan, bytes, draining, interval);
    for (auto i = start_region; i <= last_region; ++i)
    {
        history_[bucket(ino, i)] = {ino, i, clock_ + 1, overwrite && recent(ino, i)};
    }
    ++clock_;
    if (overwrite && !hot)
    {
        counters_.cooled_bytes += bytes.size();
    }
    for (const auto& part : plan)
    {
        auto& current = streams_.at(part.lba / zone_length_);
        if (current != stream::unknown && current != kind)
        {
            counters_.mixed_bytes += part.bytes.size();
        }
        current = kind;
    }
    (hot ? counters_.hot_bytes : counters_.cold_bytes) += bytes.size();
}
} // namespace tau::shora
