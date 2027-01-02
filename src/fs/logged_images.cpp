#include "logged_state.hpp"

namespace tau::shora
{
void logged_session::cache_installed(std::size_t bytes)
{
    auto& s = *state_;
    const auto ram = std::min(bytes / page, s.image_limit);
    const auto pages = std::min<std::uint64_t>(s.config.segments * s.config.segment_bytes / page, 1U << 20);
    const auto count = ram && s.writer ? std::bit_ceil(pages) : 0;
    std::vector<state::ring_image> ring;
    std::vector<std::uint32_t> buckets(count);
    if (count)
    {
        ring.reserve(count + 1);
        ring.emplace_back();
    }
    s.recent.assign(ram, {});
    s.ring.swap(ring);
    s.buckets.swap(buckets);
    s.cursor = 0;
}

void logged_session::drop_installed(std::uint64_t ino)
{
    state_->invalidate(ino, 0, UINT64_MAX);
}

auto logged_session::state::candidate(dirty_set::key id) -> clean_image&
{
    return recent[(id.ino * 0x9e3779b97f4a7c15ULL + id.offset / page) % recent.size()];
}

// As in the dirty set, mix both halves of the offset. The caller
// serializes all changes including retirement. No allocation on insert.
std::uint32_t& logged_session::state::link(dirty_set::key id)
{
    const auto mixed = (id.ino * 0x9e3779b97f4a7c15ULL + id.offset / page) * 0xbf58476d1ce4e5b9ULL;
    auto* at = &buckets[(mixed ^ (mixed >> 32)) & (buckets.size() - 1)];
    while (*at && ring[*at].id != id)
    {
        at = &ring[*at].next;
    }
    return *at;
}

void logged_session::state::remove_image(dirty_set::key id)
{
    auto& at = link(id);
    if (at)
    {
        auto& old = ring[at];
        at = old.next;
        old = {};
    }
}

void logged_session::state::remember(dirty_set::key id, const dirty& value)
{
    const auto& ref = std::get<location>(value.data);
    auto& ram = candidate(id);
    if (ref.resident())
    {
        ram = {id, ref, value.crc};
    }
    else if (ram.id == id)
    {
        ram = {};
    }
    // Only the surviving LSN of this key can reach this point.
    cursor = cursor == buckets.size() ? 1 : cursor + 1;
    if (cursor == ring.size())
    {
        ring.emplace_back();
    }
    else if (ring[cursor].id.ino)
    {
        remove_image(ring[cursor].id);
    }
    auto& at = link(id);
    ring[cursor] = {id, ref.position, value.crc};
    if (at)
    {
        // Splice out the version shadowed by the inline write.
        ring[cursor].next = ring[at].next;
        ring[at] = {};
    }
    at = cursor;
}

void logged_session::state::invalidate(std::uint64_t ino, std::uint64_t start, std::uint64_t stop)
{
    if (!cursor)
    {
        return;
    }
    // A sparse punch or truncate can span the entire address space.
    const auto covers = [&](dirty_set::key id) { return id.ino == ino && id.offset >= start && id.offset < stop; };
    if (stop == UINT64_MAX || (stop - start) / page >= ring.size())
    {
        for (auto& entry : recent)
        {
            if (covers(entry.id))
            {
                entry = {};
            }
        }
        for (const auto& entry : ring)
        {
            if (covers(entry.id))
            {
                remove_image(entry.id);
            }
        }
        return;
    }
    for (auto offset = start; offset < stop; offset += page)
    {
        const dirty_set::key id{ino, offset};
        auto& entry = candidate(id);
        if (entry.id == id)
        {
            entry = {};
        }
        remove_image(id);
    }
}

bool logged_session::state::eligible(dirty_set::key id) const
{
    // Inode numbers are never reused. Unlink and rename over a
    // victim invalidate all its entries at once, even if its last
    // handle keeps the orphan visible. No ring walk under the guard.
    const auto* f = visible(id.ino);
    return f && f->parent != shora_fs::unlinked && id.offset < f->size && f->size - id.offset >= page;
}

// Reservations on both legs include the next segment header and PAD.
// An append can stage bytes or publish with the guard dropped. Its
// entire range is already charged before the first such write.
bool logged_session::state::intact(std::uint64_t position) const
{
    if (!writer)
    {
        return false;
    }
    const auto end = writer->reserved_end();
    return position <= end && end - position >= page && end - position <= config.segments * config.segment_bytes;
}

// Reserve before admission. The current group can exceed the target
// on a small ring, but is itself bounded by max_group_bytes.
void logged_session::state::prepare_images(std::size_t count) const
{
    const auto spare = image_limit - std::min(image_limit, pending.size() + committing.size() + images.size());
    const auto need = std::max(count, images.size() + std::min(spare, count));
    while (images.size() < need)
    {
        images.emplace_back();
    }
}

void logged_session::state::commit_images()
{
    images.splice(images.begin(), pending);
}

// All pages in a batch lie in one segment. Use aligned reads even for
// a page starting in the middle of an item header's sector. Trust only
// the CRC already authenticated by the scan or computed before append.
void logged_session::state::fetch(std::span<const dirty* const> batch) const
{
    const auto unit = config.alignment;
    const auto first = std::get<location>(batch.front()->data).position / unit * unit;
    const auto last = std::get<location>(batch.back()->data).position + page;
    const auto length = (last - first + unit - 1) / unit * unit;
    for (const auto& log : logs)
    {
        if (!log)
        {
            continue;
        }
        try
        {
            const auto bytes = wl::format_v5::read_exact(*log, wl::format_v5::physical(config, first), length);
            for (const auto* value : batch)
            {
                const auto& ref = std::get<location>(value->data);
                const auto source = std::span(bytes).subspan(ref.position - first, page);
                require(crc32c(source) == value->crc, errc::io, "damaged logged page");
                prepare_images(1);
                auto slot = std::prev(images.end());
                slot->bytes = std::make_shared<const byte_buffer>(source.begin(), source.end());
                slot->position = ref.position;
                ref.slot = slot;
                images.splice(images.begin(), images, slot);
            }
            return;
        }
        catch (const error&)
        {
            // A short read or a damaged image can still have a good mirror.
            continue;
        }
    }
    throw error(errc::io, "no verified logged page");
}

const byte_buffer& logged_session::state::load(const dirty& value) const
{
    if (const auto* local = std::get_if<byte_buffer>(&value.data))
    {
        return *local;
    }
    const auto& ref = std::get<location>(value.data);
    if (!writer || value.lsn <= space.committed)
    {
        if (ref.resident())
        {
            images.splice(images.begin(), images, ref.current());
        }
        else
        {
            const std::array batch{&value};
            fetch(batch);
        }
    }
    return *ref.current()->bytes;
}

auto logged_session::state::inline_page(std::uint64_t ino, std::uint64_t offset) const -> const dirty*
{
    check_health();
    const auto node = nodes.find(ino);
    if (node == nodes.end() || offset % page || offset >= node->second.info.size
        || node->second.info.size - offset < page)
    {
        return nullptr;
    }
    const auto it = node->second.pages.find(offset);
    return it == node->second.pages.end() || it->second.direct ? nullptr : &it->second;
}

// A slot can be recycled and a physical segment can wrap during the
// read. Retain only immutable bytes or an absolute address and CRC.
auto logged_session::prepare_image(std::uint64_t ino, std::uint64_t offset) const -> std::optional<image_read>
{
    auto& s = *state_;
    const auto* value = s.inline_page(ino, offset);
    image_read read(*this);
    read.ino_ = ino;
    read.offset_ = offset;
    if (!value)
    {
        const dirty_set::key id{ino, offset};
        if (s.buckets.empty() || offset % page || !s.eligible(id))
        {
            return {};
        }
        const auto& ram = s.candidate(id);
        if (ram.id == id && ram.ref.resident())
        {
            read.crc_ = ram.crc;
            read.position_ = ram.ref.position;
            read.bytes_ = ram.ref.current()->bytes;
        }
        else if (const auto at = s.link(id))
        {
            read.position_ = s.ring[at].position;
            read.crc_ = s.ring[at].crc;
            read.from_log_ = true;
        }
        else
        {
            ++s.installed_misses;
            return {};
        }
        if (!s.intact(read.position_)
            || (read.from_log_
                && std::ranges::any_of(s.logs, [](const auto& leg) { return leg && !leg->concurrent_reads(); })))
        {
            ++s.installed_rejected;
            return {};
        }
        return read;
    }
    const auto& ref = std::get<state::location>(value->data);
    read.lsn_ = value->lsn;
    read.crc_ = value->crc;
    read.position_ = ref.position;
    if (ref.resident())
    {
        read.bytes_ = ref.current()->bytes;
    }
    else if (
        (s.writer && value->lsn > s.space.committed)
        || std::ranges::any_of(s.logs, [](const auto& leg) { return leg && !leg->concurrent_reads(); })
    )
    {
        return {};
    }
    return read;
}

void logged_session::image_read::fetch()
{
    if (bytes_)
    {
        if (crc32c(*bytes_) != crc_)
        {
            bytes_.reset();
        }
        return;
    }
    // Binding and log handles are immutable for the life of a session.
    const auto& s = *owner_->state_;
    const auto unit = s.config.alignment;
    const auto first = position_ / unit * unit;
    const auto length = page + (first == position_ ? 0 : unit);
    for (const auto& log : s.logs)
    {
        if (!log)
        {
            continue;
        }
        try
        {
            const auto bytes = wl::format_v5::read_exact(*log, wl::format_v5::physical(s.config, first), length);
            const auto source = std::span(bytes).subspan(position_ - first, page);
            if (crc32c(source) == crc_)
            {
                bytes_ = std::make_shared<const byte_buffer>(source.begin(), source.end());
                return;
            }
        }
        catch (const error&)
        {
            continue;
        }
    }
}

std::shared_ptr<const byte_buffer> logged_session::image_read::finish() const
{
    auto& s = *owner_->state_;
    if (!lsn_)
    {
        // A verified read can race a lap, an edit or cache drop.
        // No failure of this optional source fences the writer.
        const dirty_set::key id{ino_, offset_};
        const auto at = s.buckets.empty() ? 0 : s.link(id);
        if (!bytes_ || !at || s.ring[at].position != position_ || s.ring[at].crc != crc_ || !s.intact(position_)
            || !s.eligible(id) || s.inline_page(ino_, offset_))
        {
            ++s.installed_rejected;
            return {};
        }
        auto& ram = s.candidate(id);
        if (ram.id != id || ram.ref.position != position_ || !ram.ref.resident())
        {
            s.prepare_images(1);
            auto slot = std::prev(s.images.end());
            *slot = {position_, bytes_};
            ram = {id, {position_, slot}, crc_};
        }
        s.images.splice(s.images.begin(), s.images, ram.ref.current());
        if (from_log_)
        {
            ++s.installed_log_hits;
        }
        else
        {
            ++s.installed_hits;
        }
        return bytes_;
    }
    const auto* value = s.inline_page(ino_, offset_);
    if (!value || value->lsn != lsn_ || std::get<state::location>(value->data).position != position_)
    {
        return {};
    }
    if (!bytes_)
    {
        s.failed = true;
        throw error(errc::io, "no verified logged page");
    }
    if (!s.writer || lsn_ <= s.space.committed)
    {
        const auto& ref = std::get<state::location>(value->data);
        if (!ref.resident())
        {
            s.prepare_images(1);
            auto slot = std::prev(s.images.end());
            *slot = {position_, bytes_};
            ref.slot = slot;
        }
        s.images.splice(s.images.begin(), s.images, ref.current());
    }
    return bytes_;
}

// The installer already scans the whole frozen prefix sequentially.
// Only forward copies need their images earlier, before freezing R.
// Selection returns them in log order (LSN then logical offset).
void logged_session::state::prefetch(const dirty_set::pack& plan) const
{
    std::vector<const dirty*> batch;
    std::uint64_t first = 0;
    std::uint64_t end = 0;
    for (const auto& p : plan.carry)
    {
        const auto& value = nodes.at(p.id.ino).pages.at(p.id.offset);
        const auto& ref = std::get<location>(value.data);
        if (ref.resident())
        {
            // Keep a hit ahead of the pages displaced by this batch.
            images.splice(images.begin(), images, ref.current());
            continue;
        }
        const auto pos = ref.position;
        if (!batch.empty()
            && (pos < end || pos - end > 64_KiB || pos + page - first > member_transfer
                || pos / config.segment_bytes != first / config.segment_bytes))
        {
            fetch(batch);
            batch.clear();
        }
        if (batch.empty())
        {
            first = pos / config.alignment * config.alignment;
        }
        end = pos + page;
        batch.push_back(&value);
    }
    if (!batch.empty())
    {
        fetch(batch);
    }
}
} // namespace tau::shora
