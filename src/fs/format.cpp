#include <tau/shora/io/path_timing.hpp>
#include "history.hpp"
#include "names.hpp"
#include "ownership.hpp"
#include "staging.hpp"

#include <algorithm>
#include <bit>
#include <utility>

#include <unistd.h>

namespace tau::shora
{
namespace
{
constexpr std::uint8_t regular = 1, folder = 2, continuation = 3, mapping = 4, attribute = 7;
// Format 3 with log anchors, only while a write log is bound.
constexpr std::uint32_t logged_context = 6;
constexpr std::uint32_t delta_context = 7;
} // namespace

shora_fs::shora_fs(
    stripe_array& array,
    std::string volume,
    mode access,
    std::uint32_t metadata_pages,
    std::uint32_t format_version,
    std::optional<history_options> history
)
    : shora_fs(
          array,
          std::move(volume),
          access,
          metadata_pages,
          format_version,
          {},
          nullptr,
          log_access::ordinary,
          history
      )
{
}

shora_fs::shora_fs(
    stripe_array& array,
    std::string volume,
    mode access,
    std::uint32_t metadata_pages,
    std::uint32_t format_version,
    std::shared_ptr<void> lease,
    fsck_scan* scan,
    log_access log,
    std::optional<history_options> history,
    bool metadata_only
)
    : bounded_(
          access == mode::bounded_check || access == mode::bounded_read_only ? std::make_unique<read_index>() : nullptr
      )
    , scan_(scan)
    , version_(format_version)
    , array_(array)
    , volume_(std::move(volume))
    , index_("fs/" + volume_)
    , lease_(lease ? std::move(lease) : array.acquire_volume(volume_))
    , writable_(access == mode::mount || access == mode::format)
    , sectors_(page / array.block_size())
    , names_(bounded_ ? nullptr : std::make_unique<name_index>())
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
    zone_capacity_bytes_ = checked_mul(zones.front().capacity, array.block_size());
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
    require(
        !history || (access == mode::format && version_ == 4),
        errc::invalid,
        "history policy requires Format 4 creation"
    );
    if (access == mode::format)
    {
        require(
            version_ == 2 || version_ == 3 || (version_ == 4 && array.format_version() == 9),
            errc::unsupported,
            "unsupported shoraFS creation format"
        );
        if (version_ >= 3)
        {
            root_info_.attrs = initial_attributes(geteuid(), getegid(), 0700);
        }
        const auto pages =
            metadata_pages
                ? metadata_pages
                : static_cast<std::uint32_t>(std::clamp<std::uint64_t>(capacity / 8_MiB, 384, paged_index::max_pages));
        require(pages >= 32 && pages <= paged_index::max_pages, errc::bounds, "invalid metadata arena");
        if (version_ == 4)
        {
            auto policy = history.value_or(history_options{});
            if (!policy.slots)
            {
                policy.slots = pages * slots_per_page / 4;
            }
            require(
                policy.period_ns && policy.period_ns <= INT64_MAX && policy.slots <= pages * slots_per_page,
                errc::bounds,
                "invalid history policy"
            );
            catalogue_ = std::make_unique<catalogue>();
            catalogue_->policy = policy;
            catalogue_->sampled = unix_ns();
        }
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
    live_.assign(streams_.size(), 0);
    require(!bounded_ || (!writable_ && !scan_), errc::invalid, "invalid bounded read mode");
    require(!metadata_only || !writable_, errc::invalid, "damage attribution requires read-only metadata");
    load(access, log, metadata_only, zones);
    if (version_ < 3)
    {
        live_ = live_sectors();
        for (auto& entry : nodes_)
        {
            counters_.live += entry.second.info.allocated;
            entry.second.version = transaction_;
        }
    }
    if (writable_)
    {
        history_.resize(8192);
        configure_cache(16_MiB);
    }
    // This volume's tree may have enrolled before the native checksum
    // tree. Do not admit volatile writes in the interval between them.
    require(
        !writable_ || (array.writable() && array.index_writable(index_)),
        errc::read_only,
        "filesystem requires a writable array"
    );
}

shora_fs::shora_fs(stripe_array& reader, const shora_fs& source)
    : delta_table_(source.delta_table_)
    , version_(source.version_)
    , array_(reader)
    , volume_(source.volume_)
    , index_(source.index_)
    , writable_(false)
    , sectors_(source.sectors_)
    , high_(source.high_)
    , transaction_(source.transaction_)
    , zone_length_(source.zone_length_)
    , zone_capacity_bytes_(source.zone_capacity_bytes_)
    , streams_(source.streams_.size(), stream::unknown)
{
}

shora_fs::~shora_fs() = default;

shora_fs::edit::~edit()
{
    if (widened)
    {
        fs.array_.store_.install_.file = nullptr;
    }
}

void shora_fs::free_slots::prepare(std::uint32_t high)
{
    words.resize((high + 63ULL) / 64);
}

void shora_fs::free_slots::release(std::uint32_t slot)
{
    if (nonempty && !words[slot / 64])
    {
        (*nonempty)[slot / 4096] |= 1ULL << (slot / 64 % 64);
    }
    words[slot / 64] |= 1ULL << (slot % 64);
    ++count;
    top = std::max(top, slot + 1);
}

void shora_fs::free_slots::claim(std::uint32_t slot)
{
    const auto bit = 1ULL << (slot % 64);
    auto& word = words[slot / 64];
    require(word & bit, errc::corrupt, "duplicate metadata slot");
    word &= ~bit;
    if (nonempty && !word)
    {
        const auto it = nonempty->find(slot / 4096);
        it->second &= ~(1ULL << (slot / 64 % 64));
        if (!it->second)
        {
            nonempty->erase(it);
        }
    }
    --count;
}

std::uint32_t shora_fs::free_slots::previous(std::uint32_t cursor) const
{
    while (cursor)
    {
        auto index = (cursor - 1) / 64;
        auto word = words[index] & (UINT64_MAX >> (63 - (cursor - 1) % 64));
        if (word)
        {
            return index * 64 + 63 - std::countl_zero(word);
        }
        if (nonempty)
        {
            auto it = nonempty->upper_bound(index / 64);
            require(it != nonempty->begin(), errc::corrupt, "missing free slots");
            --it;
            auto mask = it->second;
            if (it->first == index / 64)
            {
                mask &= (1ULL << (index % 64)) - 1;
                if (!mask)
                {
                    require(it != nonempty->begin(), errc::corrupt, "missing lower free slots");
                    mask = (--it)->second;
                }
            }
            index = it->first * 64 + 63 - std::countl_zero(mask);
            return index * 64 + 63 - std::countl_zero(words[index]);
        }
        cursor = index * 64;
    }
    throw error(errc::corrupt, "invalid free slot count");
}

void shora_fs::free_slots::consume_to(std::size_t remaining)
{
    while (count > remaining)
    {
        top = previous(top);
        claim(top);
    }
    top = count ? previous(top) + 1 : 0;
}

shora_fs::edit::edit(shora_fs& owner)
    : fs(owner)
    , next(fs.next_)
    , high(fs.high_)
    , head(fs.head_)
    , version(fs.version_)
    , cursor(fs.free_.top)
    , remaining(fs.free_.size())
    , reserved(fs.reserved_slots())
{
    fs.require_writable();
    if (version >= 3)
    {
        // Two keys each for an inode, its attributes and a first extent.
        changes.reserve(6);
    }
    if (fs.catalogue_)
    {
        versions = std::make_unique<history_delta>(*fs.catalogue_);
    }
}

std::uint32_t shora_fs::edit::allocate()
{
    if (versions && released.empty() && !remaining && high == fs.limit_)
    {
        if (!versions->prune(*this))
        {
            versions->evict(*this);
        }
    }
    if (!released.empty())
    {
        const auto slot = released.back();
        released.pop_back();
        return slot;
    }
    // Reuse within the same edit is free. New allocations must leave
    // enough space for acknowledged writes in both volatile windows.
    require(remaining + (fs.limit_ - high) > reserved, errc::no_space, "shoraFS metadata full");
    if (remaining)
    {
        --remaining;
        cursor = fs.free_.previous(cursor);
        return cursor;
    }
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
    // A namespace operation can patch both a link and a timestamp
    // on the same inode. The last image of each slot is authoritative.
    auto position = changes.size();
    if (version >= 3)
    {
        position = modified.emplace(slot, position).first->second;
    }
    for (unsigned half = 0; half < 2; ++half)
    {
        paged_index::index_payload payload{};
        std::ranges::copy(std::span(e.bytes).subspan(half * 32ULL, 32), payload.begin());
        if (position + half == changes.size())
        {
            changes.push_back({std::uint64_t{slot} * 2 + half, payload});
        }
        else
        {
            changes[position + half].value = payload;
        }
    }
}

void shora_fs::edit::put_inode(const inode& item, std::uint32_t link, std::uint32_t first)
{
    const auto& f = item.info;
    encoder e;
    e.bytes.reserve(64);
    e.u8(f.directory ? folder : regular);
    e.u64(f.ino);
    e.u64(f.size);
    e.u64(f.parent);
    e.u32(link);
    e.u32(first);
    e.u32(version >= 3 ? item.names.attrs : item.names.parts.front());
    e.u8(static_cast<std::uint8_t>(f.name.size()));
    for (char ch : std::string_view(f.name).substr(0, inline_name))
    {
        e.u8(ch);
    }
    put(item.slot, std::move(e));
    if (version >= 3)
    {
        put_attributes(item, f);
    }
}

void shora_fs::edit::put_attributes(const inode& item, const file& updated)
{
    require(
        version >= 3 && item.names.attrs != none && item.info.ino == updated.ino,
        errc::corrupt,
        "bad attribute target"
    );
    if (versions && updated.ino < fs.next_)
    {
        const auto& old = fs.nodes_.at(updated.ino).info;
        if (old.attrs != updated.attrs || old.size != updated.size || old.parent != updated.parent
            || old.name != updated.name)
        {
            remember(old);
        }
    }
    encoder e;
    e.bytes.reserve(64);
    e.u8(attribute);
    e.u64(updated.ino);
    e.u32(item.names.parts.front());
    encode_attributes(e, updated);
    put(item.names.attrs, std::move(e));
}

void shora_fs::edit::put_root(const file& updated)
{
    require(version >= 3 && updated.ino == root, errc::corrupt, "bad root attributes");
    if (versions)
    {
        remember(fs.root_info_);
    }
    root_attributes = updated.attrs;
}

void shora_fs::edit::put_name(inode& item)
{
    const auto& name = item.info.name;
    if (version >= 3)
    {
        item.names.attrs = allocate();
    }
    auto& parts = item.names.parts;
    std::size_t count = 0;
    for (std::size_t i = inline_name; i < name.size(); i += more_name)
    {
        parts.at(count++) = allocate();
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        encoder e;
        e.bytes.reserve(64);
        e.u8(continuation);
        e.u64(item.info.ino);
        e.u32(i + 1 == count ? none : parts[i + 1]);
        for (char ch : std::string_view(name).substr(inline_name + i * more_name, more_name))
        {
            e.u8(ch);
        }
        put(parts[i], std::move(e));
    }
}

void shora_fs::edit::release_name(const name_slots& names)
{
    if (names.attrs != none)
    {
        released.push_back(names.attrs);
    }
    for (auto slot : names.parts)
    {
        if (slot == none)
        {
            break;
        }
        released.push_back(slot);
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

byte_buffer shora_fs::context(
    std::uint32_t version,
    std::uint64_t next,
    std::uint32_t head,
    std::uint32_t high,
    std::uint32_t live,
    const std::optional<attributes>& updated_root,
    const catalogue* versions
) const
{
    encoder e;
    e.bytes.reserve(96 + volume_.size());
    e.string("shoraFS");
    e.u32(delta_slots_ ? delta_context : log_points_ ? logged_context : version);
    e.string(volume_);
    e.u64(checked_add(transaction_, 1));
    e.u64(next);
    e.u32(head);
    e.u32(high);
    e.u32(live);
    if (version >= 3)
    {
        auto entry = root_info_;
        if (updated_root)
        {
            entry.attrs = *updated_root;
        }
        encode_attributes(e, entry);
    }
    if (log_points_)
    {
        for (const auto& point : {log_points_->applied, log_points_->required})
        {
            e.u64(point.lsn);
            e.u64(point.end);
            e.blob(point.chain);
        }
        e.u64(log_pack_.lba);
        e.u64(log_pack_.bytes);
        e.u32(log_pack_.crc);
        if (delta_slots_)
        {
            e.u32(delta_base_);
            e.u32(delta_slots_);
        }
    }
    if (versions)
    {
        versions->encode(e);
    }
    return frame(e.bytes);
}

void shora_fs::edit::publish(std::span<const append> plan, bool append_group)
{
    const io::path_timing::scope timing(io::path_timing::phase::publish);
    // Collection and native range edits have no log installer. They
    // enter here with a complete logical edit and a clean file tree.
    const bool native = fs.delta_slots_ && !encoded;
    if (native)
    {
        const auto extra = static_cast<std::uint32_t>((modified.size() + 15) / 16 * 17);
        if (fs.fold_ || !fs.delta_room(extra))
        {
            fs.array_.flush();
            fs.fold_deltas();
        }
        else
        {
            pack_deltas();
        }
    }
    // Native completion runs after the device write. A change set that
    // cannot fit even a clean overlay must never enter that queue.
    if (versions ? !versions->store(*this)
                 : version >= 3 && !plan.empty() && !fs.array_.index_batch_fits(fs.index_, publication()))
    {
        throw staging::edit_too_wide{};
    }
    const auto limit =
        fs.array_.store_.install_.file ? paged_index::max_install_changes : paged_index::max_deferred_changes;
    require(publication().size() <= limit, errc::no_space, "extent edit exceeds publication budget");
    if (native && encoded)
    {
        seal_deltas();
    }
    fs.free_.prepare(high);
    auto context = fs.context(
        version,
        next,
        head,
        high - trimmed,
        static_cast<std::uint32_t>(high - remaining - released.size()),
        root_attributes,
        versions.get()
    );
    if (plan.size() == 1)
    {
        stripe_array::index_update update{
            fs.index_,
            publication(),
            std::move(context),
            fs.append_limit_ > run_bytes,
            fs.defer_band_close_,
            append_group,
            packed_writeback,
            fs.stage_ && fs.stage_->syncing
        };
        if (versions)
        {
            fs.array_.test_point("history.before");
        }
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
        if (versions)
        {
            fs.array_.test_point("history.before");
        }
        fs.array_.index_apply(fs.volume_, fs.index_, publication(), context, fs.lease_);
    }
    if (versions)
    {
        fs.array_.test_point("history.after");
        versions->commit(fs);
    }
    if (root_attributes)
    {
        fs.root_info_.attrs = *root_attributes;
    }
    for (auto [zone, sectors] : retired_sectors)
    {
        fs.live_[zone] -= sectors;
        fs.counters_.live -= sectors * fs.array_.block_size();
    }
    ++fs.transaction_;
    if (fs.stage_ && fs.stage_->audit)
    {
        ++fs.counters_.gc_audit_invalidations;
        ++fs.stage_->audit_discards;
        fs.stage_->audit.reset();
    }
    fs.version_ = version;
    fs.head_ = head;
    fs.next_ = next;
    fs.high_ = high;
    fs.free_.consume_to(remaining);
    for (auto slot : released)
    {
        fs.free_.release(slot);
    }
    if (trimmed)
    {
        fs.free_.consume_to(fs.free_.size() - trimmed);
        fs.high_ -= trimmed;
    }
    // The log installer times and verifies its own checkpoint.
    if (native && encoded)
    {
        fs.array_.flush();
        if (!deltas.empty() || trimmed)
        {
            fs.load_deltas(previous_delta);
        }
    }
}

std::array<std::uint8_t, 60> shora_fs::read_slot(std::uint32_t slot, stripe_array::pair_scan* scan) const
{
    require(slot < high_, errc::corrupt, "out of range slot");
    // Every slot starts on an even key, so both halves share one radix leaf.
    const auto record = slot_pair(slot, scan);
    std::array<std::uint8_t, 64> scratch{};
    static_assert(sizeof(record) == scratch.size());
    std::ranges::copy(record[0], scratch.begin());
    std::ranges::copy(record[1], scratch.begin() + record[0].size());
    decoder trailer{std::span(scratch).last(4)};
    const auto sum = trailer.u32();
    for (unsigned i = 0; i < 4; ++i)
    {
        scratch[60 + i] = static_cast<std::uint8_t>(slot >> (i * 8));
    }
    require(crc32c(scratch) == sum, errc::corrupt, "bad slot checksum");
    std::array<std::uint8_t, 60> body{};
    std::ranges::copy_n(scratch.begin(), body.size(), body.begin());
    return body;
}

shora_fs::inode shora_fs::decode_inode(
    std::uint32_t& slot,
    std::uint64_t& previous,
    const std::function<void(std::uint32_t)>& mark,
    stripe_array::pair_scan* scan
) const
{
    require(!scan || scan->transaction == transaction_, errc::corrupt, "mutation during inode walk");
    std::array<std::uint8_t, 60> scratch{};
    auto record = [&](std::uint32_t slot)
    {
        if (mark)
        {
            mark(slot);
        }
        scratch = read_slot(slot, scan);
        return decoder{scratch};
    };
    if (scan_)
    {
        scan_->ino = 0;
    }
    auto r = record(slot);
    const auto kind = r.u8();
    file f{r.u64(), r.u64(), {}, r.u64(), kind == folder};
    require((kind == regular || kind == folder) && f.ino > root && f.ino < previous, errc::corrupt, "bad inode chain");
    previous = f.ino;
    if (scan_)
    {
        scan_->ino = f.ino;
        ++scan_->report.inodes;
    }
    inode item;
    item.slot = slot;
    slot = r.u32();
    auto data = r.u32();
    auto link = r.u32();
    const auto len = r.u8();
    // The on-disk length is a single byte. Avoid retaining the excess
    // string capacity from repeatedly appending name continuations.
    f.name.reserve(len);
    for (unsigned i = 0; i < std::min<unsigned>(len, inline_name); ++i)
    {
        f.name += static_cast<char>(r.u8());
    }
    finish_slot(r);
    if (version_ >= 3)
    {
        item.names.attrs = link;
        auto attrs = record(link);
        require(attrs.u8() == attribute && attrs.u64() == f.ino, errc::corrupt, "misdirected attributes");
        link = attrs.u32();
        decode_attributes(attrs, f);
        finish_slot(attrs, item.names.attrs);
    }
    std::size_t part_index = 0;
    while (f.name.size() < len)
    {
        item.names.parts.at(part_index++) = link;
        auto part = record(link);
        require(part.u8() == continuation && part.u64() == f.ino, errc::corrupt, "misdirected name");
        link = part.u32();
        for (unsigned j = 0; j < more_name && f.name.size() < len; ++j)
        {
            f.name += static_cast<char>(part.u8());
        }
        finish_slot(part);
    }
    require(link == none, errc::corrupt, "overlong name");
    item.info = std::move(f);
    item.tree_root = data;
    return item;
}

void shora_fs::load(mode access, log_access log, bool metadata_only, std::span<const stripe_zone_report> zones)
{
    auto* bounded = bounded_.get();
    const bool verify_data = (access == mode::check || access == mode::bounded_check) && log != log_access::replay;
    auto encoded = array_.index_context(index_);
    auto raw = unframe(encoded);
    require(!scan_ || frame(raw) == encoded, errc::corrupt, "trailing filesystem context bytes");
    decoder d{raw};
    require(d.string() == "shoraFS", errc::corrupt, "wrong filesystem");
    version_ = d.u32();
    const bool deltas = log != log_access::ordinary && version_ == delta_context;
    const bool anchored = deltas || (log != log_access::ordinary && version_ == logged_context);
    if (anchored)
    {
        version_ = 3;
    }
    require(!bounded || version_ == 3, errc::unsupported, "bounded reader requires Format 3");
    require(!scan_ || !scan_->ordered || version_ == 3, errc::unsupported, "ordered verification requires Format 3");
    require(d.string() == volume_, errc::corrupt, "wrong volume");
    transaction_ = d.u64();
    next_ = d.u64();
    if (scan_)
    {
        scan_->report.format_version = version_;
        scan_->report.transaction = transaction_;
    }
    require(transaction_ && next_ >= 2, errc::corrupt, "invalid filesystem counters");
    if (version_ == 1)
    {
        load_legacy(d);
        validate(metadata_only);
        return;
    }
    require(
        version_ == 2 || version_ == 3 || (version_ == 4 && array_.format_version() == 9),
        errc::unsupported,
        "unsupported shoraFS version"
    );
    const auto stats = array_.index_stats(index_);
    limit_ = stats.total_pages * slots_per_page;
    head_ = d.u32();
    high_ = d.u32();
    const auto recorded_high = high_;
    const auto live = d.u32();
    if (version_ >= 3)
    {
        decode_attributes(d, root_info_);
    }
    if (anchored)
    {
        auto anchor = [&]
        {
            write_log::anchor point{d.u64(), d.u64()};
            const auto digest = d.blob(point.chain.size());
            require(digest.size() == point.chain.size(), errc::corrupt, "invalid log anchor");
            std::ranges::copy(digest, point.chain.begin());
            return point;
        };
        log_points_ = write_log::recovery_points{anchor(), anchor()};
        log_pack_ = {d.u64(), d.u64(), d.u32()};
        if (deltas)
        {
            delta_base_ = d.u32();
            delta_slots_ = d.u32();
        }
        require(log_points_->applied.lsn, errc::corrupt, "invalid logged context");
    }
    if (version_ == 4)
    {
        require(!array_.journal_loss() && frame(raw) == encoded, errc::corrupt, "untrustworthy history context");
        load_history(d);
    }
    d.end();
    if (scan_ && !catalogue_ && stats.entries != std::uint64_t{high_} * 2)
    {
        // Both halves of every allocated slot remain present after unlink.
        // Count alone cannot prove a dense prefix. Also verify each pair and
        // its position-bound CRC. Never follow a link newly in range.
        require(stats.entries % 2 == 0 && stats.entries / 2 <= limit_, errc::corrupt, "invalid slot pair count");
        high_ = static_cast<std::uint32_t>(stats.entries / 2);
    }
    require(
        stats.total_pages >= 32 && array_.index_limit(index_) == std::uint64_t{limit_} * 2 && high_ <= limit_
            && stats.entries == stored_keys() && live <= high_,
        errc::corrupt,
        "invalid slot accounting"
    );
    if (deltas)
    {
        load_deltas(0);
    }
    if (log == log_access::replay)
    {
        counts_ = std::make_unique<subtree_counts>();
    }
    // Inodes, AVL nodes and proof chains share the same radix leaves.
    // Read those pages in physical order, then follow the links in the
    // original validation order. Drop both working sets on every exit.
    const bool batch = version_ == 3 && !bounded && live;
    const auto records = batch && !deltas ? array_.begin_index_scan(index_, 262144) : nullptr;
    const bool check_data = verify_data && !metadata_only;
    const auto sums = batch && check_data && !(scan_ && scan_->ordered)
                          ? array_.begin_index_scan(stripe_array::checksum_index, 65536)
                          : nullptr;
    free_.prepare(high_);
    std::ranges::fill(free_.words, UINT64_MAX);
    if (high_ % 64)
    {
        free_.words.back() = (1ULL << (high_ % 64)) - 1;
    }
    free_.count = free_.top = high_;
    auto mark = [&](std::uint32_t slot)
    {
        if (scan_)
        {
            scan_->slot = slot;
        }
        require(slot < high_ && slot < recorded_high, errc::corrupt, "out of range slot");
        free_.claim(slot);
    };
    std::array<std::uint8_t, 60> scratch{};
    auto record = [&](std::uint32_t slot)
    {
        mark(slot);
        scratch = read_slot(slot);
        return decoder{scratch};
    };
    auto previous = next_;
    // Only the initial, immutable chain walk can share this weak
    // reference across inodes. Every slot still passes mark and CRC.
    stripe_array::pair_scan chain{transaction_, (high_ + 31ULL) / 32};
    chain.sequential = stripe_array::pair_scan::last_leaf{};
    tree_claims claims{zones, chain};
    for (auto slot = head_; slot != none;)
    {
        auto parsed = decode_inode(slot, previous, mark, &chain);
        auto data = std::exchange(parsed.tree_root, none);
        const auto ino = parsed.info.ino;
        auto& item = bounded ? parsed : nodes_.try_emplace(nodes_.begin(), ino, std::move(parsed))->second;
        if (bounded)
        {
            bounded->add(ino, item.slot);
        }
        if (version_ >= 3)
        {
            load_tree(item, data, mark, claims, check_data);
            counters_.live = checked_add(counters_.live, item.info.allocated);
            item.version = transaction_;
            continue;
        }
        while (data != none)
        {
            auto part = record(data);
            require(part.u8() == mapping && part.u64() == item.info.ino, errc::corrupt, "misdirected extent");
            extent run{part.u64(), part.u64(), part.u64(), part.u64(), part.u32(), data};
            data = part.u32();
            finish_slot(part, run.slot);
            require(
                item.extents().empty() || item.extents().rbegin()->first < run.offset,
                errc::corrupt,
                "unsorted extent chain"
            );
            auto& records = item.edit_extents();
            records.emplace_hint(records.end(), run.offset, run);
        }
    }
    if (!claims.pending.empty())
    {
        claims.verify(*this);
    }
    if (catalogue_)
    {
        // History resolves unchanged names against the checked live indexes.
        validate(metadata_only);
        if (scan_)
        {
            scan_->ino = 0;
        }
        check_history(mark, claims, verify_data);
    }
    if (counts_)
    {
        auto& blocks = free_.nonempty.emplace();
        for (std::uint32_t i = 0; i < free_.words.size(); ++i)
        {
            if (free_.words[i])
            {
                blocks[i / 64] |= 1ULL << (i % 64);
            }
        }
    }
    free_.consume_to(free_.size());
    if (scan_)
    {
        scan_->ino = 0;
        // The traversal checked all live pairs. Validate the remaining
        // envelopes without ever treating stale contents as live objects.
        for (std::uint32_t i = 0; i < high_; ++i)
        {
            if (free_.words[i / 64] & (1ULL << (i % 64)))
            {
                scan_->slot = i;
                read_slot(i);
            }
        }
        scan_->slot = none;
        if (recorded_high != high_)
        {
            scan_->plan(
                "restore metadata high water mark from " + std::to_string(recorded_high) + " to "
                + std::to_string(high_)
            );
        }
        scan_->report.free_slots = free_.size();
        scan_->report.live_slots = high_ - free_.size();
    }
    require(high_ - free_.size() == live, errc::corrupt, "live slot count mismatch or orphaned metadata");
    if (version_ >= 3)
    {
        if (log == log_access::replay)
        {
            replay_ownership_ = std::make_shared<detail::extent_ownership>(std::move(claims.occupied));
        }
        validate_trees(std::move(claims), bounded != nullptr);
    }
    if (bounded)
    {
        validate_bounded(*bounded);
        return;
    }
    if (!catalogue_)
    {
        validate(metadata_only);
    }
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
        if (scan_)
        {
            scan_->ino = f.ino;
            ++scan_->report.inodes;
        }
        auto& item = nodes_[f.ino];
        item.info = f;
        for (std::uint64_t i = 0; i * page < f.size; ++i)
        {
            auto value = require_value(array_.index_get(index_, slot * 256ULL + i), errc::corrupt, "missing v1 block");
            decoder p{value};
            extent run{i * page, std::min(page, f.size - i * page), p.u64(), p.u64(), 0};
            require(p.u64() == f.ino && p.u32() == i, errc::corrupt, "misdirected v1 block");
            run.crc = p.u32();
            item.edit_extents().emplace(run.offset, run);
            ++blocks;
        }
    }
    d.end();
    require(stats.entries == blocks, errc::corrupt, "unreachable v1 block");
}

void shora_fs::validate_path(inode& item)
{
    // A rename can put a low-numbered inode below many newer directories.
    // Mark this chain until it reaches the root or a verified suffix.
    if (item.path == path_state::connected)
    {
        return;
    }
    if (item.info.parent == unlinked)
    {
        require(valid_orphan(item.info), errc::corrupt, "bad unlinked file");
        item.path = path_state::connected;
        return;
    }
    auto* last = &item;
    for (;;)
    {
        require(last->path != path_state::visiting, errc::corrupt, "directory cycle");
        last->path = path_state::visiting;
        if (last->info.parent == root)
        {
            break;
        }
        const auto it = nodes_.find(last->info.parent);
        require(it != nodes_.end() && it->second.info.directory, errc::corrupt, "missing directory");
        if (it->second.path == path_state::connected)
        {
            break;
        }
        last = &it->second;
    }
    // Parent edges are immutable during validation. Follow them a
    // second time instead of keeping a stack proportional to the depth.
    for (auto* current = &item; current != last; current = &nodes_.at(current->info.parent))
    {
        current->path = path_state::connected;
    }
    last->path = path_state::connected;
}

void shora_fs::validate(bool metadata_only)
{
    std::map<std::uint64_t, std::uint64_t> ranges;
    for (auto& [ino, item] : nodes_)
    {
        if (scan_)
        {
            scan_->ino = ino;
            scan_->slot = item.slot;
        }
        auto& f = item.info;
        require(
            valid_name(f.name) && f.size <= INT64_MAX && (!f.directory || !f.size) && names_->load(f),
            errc::corrupt,
            "bad or duplicate file"
        );
        validate_path(item);
        std::uint64_t end = 0;
        if (!item.legacy)
        {
            continue;
        }
        for (auto& [off, run] : *item.legacy)
        {
            require(
                off % page == 0 && off >= end && off < f.size && run.length && run.length <= run_bytes
                    && run.length <= f.size - off,
                errc::corrupt,
                "invalid logical extent"
            );
            end = run.end();
            if (scan_)
            {
                scan_->slot = run.slot;
            }
            if (metadata_only)
            {
                validate_extent(run, array_.report_volume_zone(volume_, run.lba / zone_length_));
                continue;
            }
            auto data = fetch(run);
            if (scan_)
            {
                ++scan_->report.extents;
                scan_->report.data_bytes += run.physical();
            }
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
