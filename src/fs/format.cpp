#include "staging.hpp"

#include <algorithm>
#include <set>

namespace tau::shora
{
namespace
{
constexpr std::uint32_t slots_per_page = 24; // leave radix branches and CoW room
constexpr unsigned inline_name = 22, more_name = 47;
constexpr std::uint8_t regular = 1, folder = 2, continuation = 3, mapping = 4;

void finish(decoder& d)
{
    require(
        std::ranges::all_of(d.bytes.subspan(d.pos), [](auto b) { return !b; }),
        errc::corrupt,
        "nonzero slot padding"
    );
}
} // namespace

shora_fs::shora_fs(stripe_array& array, std::string volume, mode access, std::uint32_t metadata_pages)
    : array_(array)
    , volume_(std::move(volume))
    , index_("fs/" + volume_)
    , lease_(array.acquire_volume(volume_))
    , writable_(access != mode::check)
    , sectors_(page / array.block_size())
{
    require(
        sectors_ && std::uint64_t{sectors_} * array.block_size() == page,
        errc::unsupported,
        "incompatible sector size"
    );
    require(!array.has_index("block/" + volume_), errc::invalid, "translated backing volume");
    const auto zones = array.report_volume(volume_);
    require(!zones.empty(), errc::invalid, "empty volume");
    zone_length_ = zones.front().length;
    streams_.resize(zones.size(), stream::unknown);
    std::uint64_t capacity = 0;
    for (const auto& z : zones)
    {
        require(
            z.length == zone_length_ && z.capacity % sectors_ == 0 && z.length % sectors_ == 0 && z.wp % sectors_ == 0,
            errc::unsupported,
            "unaligned filesystem zone"
        );
        capacity = checked_add(capacity, checked_mul(z.capacity, array.block_size()));
        if (access == mode::format)
        {
            require(z.state == zone_state::empty && z.wp == z.start, errc::invalid, "format needs an empty volume");
        }
    }
    if (access == mode::format)
    {
        const auto pages =
            metadata_pages
                ? metadata_pages
                : static_cast<std::uint32_t>(std::clamp<std::uint64_t>(capacity / 8_MiB, 384, paged_index::max_pages));
        require(pages >= 32 && pages <= paged_index::max_pages, errc::bounds, "invalid metadata arena");
        const auto keys = std::uint64_t{pages} * slots_per_page * 2;
        if (!array.has_index(index_))
        {
            array.create_index(volume_, index_, keys, pages, lease_);
        }
        require(
            array.index_limit(index_) == keys && array.index_stats(index_).total_pages == pages
                && array.index_context(index_).empty() && !array.index_stats(index_).entries,
            errc::invalid,
            "already formatted or incompatible index"
        );
        edit(*this).publish();
        sync();
    }
    else
    {
        require(
            !metadata_pages && array.has_index(index_),
            errc::invalid,
            "missing shoraFS index or unexpected geometry"
        );
    }
    load();
    live_ = live_sectors();
    for (auto& entry : nodes_)
    {
        counters_.live += entry.second.info.allocated;
        entry.second.version = transaction_;
    }
    if (access != mode::check)
    {
        history_.resize(8192);
        configure_cache(16_MiB);
    }
    require(!writable_ || array.index_writable(index_), errc::read_only, "filesystem requires a writable array");
}

shora_fs::edit::edit(shora_fs& owner)
    : fs(owner)
    , next(fs.next_)
    , high(fs.high_)
    , head(fs.head_)
    , remaining(fs.free_.size())
{
    require(fs.writable_, errc::read_only, "read-only filesystem");
}

std::uint32_t shora_fs::edit::allocate()
{
    if (!released.empty())
    {
        const auto slot = released.back();
        released.pop_back();
        return slot;
    }
    if (remaining)
    {
        return fs.free_[--remaining];
    }
    require(high < fs.limit_, errc::no_space, "shoraFS metadata full");
    return high++;
}

void shora_fs::edit::put(std::uint32_t slot, encoder e)
{
    require(slot < high && e.bytes.size() <= 60, errc::corrupt, "bad filesystem slot");
    e.bytes.resize(60);
    e.u32(slot);
    const auto checksum = crc32c(e.bytes);
    e.bytes.resize(60);
    e.u32(checksum);
    for (unsigned half = 0; half < 2; ++half)
    {
        paged_index::index_payload payload{};
        std::ranges::copy(std::span(e.bytes).subspan(half * 32ULL, 32), payload.begin());
        changes.push_back({std::uint64_t{slot} * 2 + half, payload});
    }
}

void shora_fs::edit::put_inode(const inode& item, std::uint32_t link, std::uint32_t first)
{
    const auto& f = item.info;
    encoder e;
    e.u8(f.directory ? folder : regular);
    e.u64(f.ino);
    e.u64(f.size);
    e.u64(f.parent);
    e.u32(link);
    e.u32(first);
    e.u32(item.names.empty() ? none : item.names.front());
    e.u8(static_cast<std::uint8_t>(f.name.size()));
    for (char ch : std::string_view(f.name).substr(0, inline_name))
    {
        e.u8(ch);
    }
    put(item.slot, std::move(e));
}

void shora_fs::edit::put_name(inode& item)
{
    const auto& name = item.info.name;
    for (std::size_t i = inline_name; i < name.size(); i += more_name)
    {
        item.names.push_back(allocate());
    }
    for (std::size_t i = 0; i < item.names.size(); ++i)
    {
        encoder e;
        e.u8(continuation);
        e.u64(item.info.ino);
        e.u32(i + 1 == item.names.size() ? none : item.names[i + 1]);
        for (char ch : std::string_view(name).substr(inline_name + i * more_name, more_name))
        {
            e.u8(ch);
        }
        put(item.names[i], std::move(e));
    }
}

void shora_fs::edit::put_extent(std::uint64_t ino, const extent& run, std::uint32_t link)
{
    encoder e;
    e.u8(mapping);
    e.u64(ino);
    e.u64(run.offset);
    e.u64(run.length);
    e.u64(run.lba);
    e.u64(run.generation);
    e.u32(run.crc);
    e.u32(link);
    put(run.slot, std::move(e));
}

void shora_fs::edit::publish(std::span<const append> plan)
{
    require(changes.size() <= paged_index::max_deferred_changes, errc::no_space, "extent edit exceeds journal budget");
    const auto required = remaining + released.size();
    if (required > fs.free_.capacity())
    {
        fs.free_.reserve(std::max(required, 2 * fs.free_.capacity()));
    }
    encoder e;
    e.string("shoraFS");
    e.u32(2);
    e.string(fs.volume_);
    const auto transaction = checked_add(fs.transaction_, 1);
    e.u64(transaction);
    e.u64(next);
    e.u32(head);
    e.u32(high);
    e.u32(static_cast<std::uint32_t>(high - remaining - released.size()));
    auto context = frame(e.bytes);
    if (plan.size() == 1)
    {
        stripe_array::index_update update{fs.index_, changes, std::move(context), fs.append_limit_ > run_bytes};
        fs.array_.write_volume(fs.volume_, plan.front().lba, plan.front().bytes, fs.lease_, &update);
    }
    else
    {
        // Multi-piece data may become unreachable after a crash. Only the
        // single metadata edit below makes any part visible by file offset.
        for (const auto& piece : plan)
        {
            fs.array_.write_volume(fs.volume_, piece.lba, piece.bytes, fs.lease_);
        }
        if (!plan.empty())
        {
            fs.array_.flush();
        }
        fs.array_.index_apply(fs.volume_, fs.index_, changes, context, fs.lease_);
    }
    fs.transaction_ = transaction;
    fs.head_ = head;
    fs.next_ = next;
    fs.high_ = high;
    fs.free_.resize(remaining);
    fs.free_.insert(fs.free_.end(), released.begin(), released.end());
}

void shora_fs::load()
{
    auto raw = unframe(array_.index_context(index_));
    decoder d{raw};
    require(d.string() == "shoraFS", errc::corrupt, "wrong filesystem");
    const auto version = d.u32();
    require(d.string() == volume_, errc::corrupt, "wrong volume");
    transaction_ = d.u64();
    next_ = d.u64();
    require(transaction_ && next_ >= 2, errc::corrupt, "invalid filesystem counters");
    if (version == 1)
    {
        load_legacy(d);
        validate();
        return;
    }
    require(version == 2, errc::unsupported, "unsupported shoraFS version");
    const auto stats = array_.index_stats(index_);
    limit_ = stats.total_pages * slots_per_page;
    head_ = d.u32();
    high_ = d.u32();
    const auto live = d.u32();
    d.end();
    require(
        stats.total_pages >= 32 && array_.index_limit(index_) == std::uint64_t{limit_} * 2 && high_ <= limit_
            && stats.entries == std::uint64_t{high_} * 2 && live <= high_,
        errc::corrupt,
        "invalid slot accounting"
    );
    std::vector<bool> seen(high_);
    byte_buffer scratch;
    auto read_slot = [&](std::uint32_t slot)
    {
        require(slot < high_ && !seen[slot], errc::corrupt, "duplicate or out of range slot");
        seen[slot] = true;
        scratch.clear();
        for (unsigned i = 0; i < 2; ++i)
        {
            auto half =
                require_value(array_.index_get(index_, std::uint64_t{slot} * 2 + i), errc::corrupt, "missing slot");
            scratch.insert(scratch.end(), half.begin(), half.end());
        }
        decoder trailer{std::span(scratch).last(4)};
        const auto sum = trailer.u32();
        for (unsigned i = 0; i < 4; ++i)
        {
            scratch[60 + i] = static_cast<std::uint8_t>(slot >> (i * 8));
        }
        require(crc32c(scratch) == sum, errc::corrupt, "bad slot checksum");
        return decoder{std::span(scratch).first(60)};
    };
    auto previous = next_;
    for (auto slot = head_; slot != none;)
    {
        auto r = read_slot(slot);
        const auto kind = r.u8();
        file f{r.u64(), r.u64(), {}, r.u64(), kind == folder};
        require(
            (kind == regular || kind == folder) && f.ino > root && f.ino < previous,
            errc::corrupt,
            "bad inode chain"
        );
        previous = f.ino;
        auto& item = nodes_[f.ino];
        item.slot = slot;
        slot = r.u32();
        auto data = r.u32();
        auto link = r.u32();
        const auto len = r.u8();
        for (unsigned i = 0; i < std::min<unsigned>(len, inline_name); ++i)
        {
            f.name += static_cast<char>(r.u8());
        }
        finish(r);
        while (f.name.size() < len)
        {
            item.names.push_back(link);
            auto part = read_slot(link);
            require(part.u8() == continuation && part.u64() == f.ino, errc::corrupt, "misdirected name");
            link = part.u32();
            for (unsigned j = 0; j < more_name && f.name.size() < len; ++j)
            {
                f.name += static_cast<char>(part.u8());
            }
            finish(part);
        }
        require(link == none, errc::corrupt, "overlong name");
        item.info = std::move(f);
        while (data != none)
        {
            auto part = read_slot(data);
            require(part.u8() == mapping && part.u64() == item.info.ino, errc::corrupt, "misdirected extent");
            extent run{part.u64(), part.u64(), part.u64(), part.u64(), part.u32(), data};
            data = part.u32();
            finish(part);
            require(
                item.data.empty() || item.data.rbegin()->first < run.offset,
                errc::corrupt,
                "unsorted extent chain"
            );
            item.data.emplace_hint(item.data.end(), run.offset, run);
        }
    }
    for (std::uint32_t slot = 0; slot < high_; ++slot)
    {
        if (!seen[slot])
        {
            free_.push_back(slot);
        }
    }
    require(high_ - free_.size() == live, errc::corrupt, "live slot count mismatch");
    validate();
}

void shora_fs::load_legacy(decoder& d)
{
    writable_ = false;
    const auto count = d.u32();
    const auto stats = array_.index_stats(index_);
    require(
        count <= 32 && stats.total_pages == 384 && array_.index_limit(index_) == 8192,
        errc::corrupt,
        "bad v1 geometry"
    );
    std::uint64_t blocks = 0;
    std::uint32_t last = 0;
    for (unsigned n = 0; n < count; ++n)
    {
        auto slot = d.u32();
        file f{d.u64(), d.u64(), d.string()};
        require(
            slot < 32 && (!n || slot > last) && f.ino > root && f.ino < next_ && f.size <= 1_MiB
                && !nodes_.contains(f.ino),
            errc::corrupt,
            "invalid v1 entry"
        );
        last = slot;
        auto& item = nodes_[f.ino];
        item.info = f;
        for (std::uint64_t i = 0; i * page < f.size; ++i)
        {
            auto value = require_value(array_.index_get(index_, slot * 256ULL + i), errc::corrupt, "missing v1 block");
            decoder p{value};
            extent run{i * page, std::min(page, f.size - i * page), p.u64(), p.u64(), 0};
            require(p.u64() == f.ino && p.u32() == i, errc::corrupt, "misdirected v1 block");
            run.crc = p.u32();
            item.data.emplace(run.offset, run);
            ++blocks;
        }
    }
    d.end();
    require(stats.entries == blocks, errc::corrupt, "unreachable v1 block");
}

void shora_fs::validate()
{
    std::map<std::uint64_t, std::uint64_t> ranges;
    std::set<std::uint64_t> connected{root};
    for (auto& [ino, item] : nodes_)
    {
        auto& f = item.info;
        require(
            valid_name(f.name) && f.size <= INT64_MAX && (!f.directory || !f.size)
                && names_.emplace(key{f.parent, f.name}, ino).second,
            errc::corrupt,
            "bad or duplicate file"
        );
        std::vector<std::uint64_t> path;
        auto parent = f.parent;
        while (parent != root)
        {
            auto it = nodes_.find(parent);
            require(it != nodes_.end() && it->second.info.directory, errc::corrupt, "missing directory");
            if (connected.contains(parent))
            {
                break;
            }
            require(path.size() < nodes_.size(), errc::corrupt, "directory cycle");
            path.push_back(parent);
            parent = it->second.info.parent;
        }
        connected.insert(path.begin(), path.end());
        connected.insert(ino);
        std::uint64_t end = 0;
        for (auto& [off, run] : item.data)
        {
            require(
                off % page == 0 && off >= end && off < f.size && run.length && run.length <= run_bytes
                    && run.length <= f.size - off,
                errc::corrupt,
                "invalid logical extent"
            );
            end = run.end();
            auto data = fetch(run);
            if (writable_ && proof_bytes_ < proof_limit)
            {
                // Only derive partial-read proofs after a full checked read.
                run.extend(data);
                admit_proofs(run, proof_bytes_);
            }
            if (item.slot == none)
            {
                require(
                    std::ranges::all_of(std::span(data).subspan(run.length), [](auto b) { return !b; }),
                    errc::corrupt,
                    "bad v1 padding"
                );
            }
            auto [it, inserted] = ranges.emplace(run.lba, run.lba + run.physical() / array_.block_size());
            require(
                inserted && (it == ranges.begin() || std::prev(it)->second <= it->first)
                    && (std::next(it) == ranges.end() || it->second <= std::next(it)->first),
                errc::corrupt,
                "overlapping physical extents"
            );
            f.allocated += run.physical();
        }
    }
}
} // namespace tau::shora
