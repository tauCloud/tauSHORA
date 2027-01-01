#include "logged_state.hpp"

namespace tau::shora
{
void logged_session::check() const
{
    const auto& s = *state_;
    s.live();
    require(!s.busy, errc::resource, "write-back in progress");
    const shora_fs checked(
        *s.array,
        s.config.volume,
        shora_fs::mode::check,
        0,
        3,
        s.base->lease_,
        nullptr,
        shora_fs::log_access::audit
    );
}

void logged_session::open_directory(std::uint64_t ino, std::uint64_t handle)
{
    const auto& self = state_->info(ino);
    require(self.directory, errc::invalid, "not a directory");
    // The cached frontend reopens the same handle at the start of a pass.
    state_->directories.insert_or_assign(std::pair{ino, handle}, state::directory{self.parent});
}

void logged_session::close_directory(std::uint64_t ino, std::uint64_t handle)
{
    state_->directories.erase({ino, handle});
}

// Save the first old entry at or after the edit. All intervening
// names were absent at open. Extend an existing gap if the next live
// entry is itself in that gap or already beyond the saved successor.
void logged_session::state::directory::preserve(const std::string& name, const file* next)
{
    const auto it = original.lower_bound(name);
    if (it != original.end())
    {
        if (it->second.first <= name)
        {
            return;
        }
        if (!next || it->second.first <= next->name)
        {
            it->second.first = name;
            return;
        }
    }
    static const std::string end(shora_fs::max_name + 1, static_cast<char>(0xff));
    original.emplace(next ? next->name : end, saved{name, next ? next->ino : 0, next && next->directory});
}

// An ordinal cookie can resume part way through a reply. Keep one name
// per 64 children reached, and merge saved ranges with the current view.
void logged_session::read_directory(
    std::uint64_t ino,
    std::uint64_t handle,
    std::uint64_t offset,
    std::vector<shora_fs::directory_entry>& out
) const
{
    state_->live();
    auto& dir = state_->directories.at({ino, handle});
    out.clear();
    if (offset >= dir.end_cookie)
    {
        return;
    }
    if (!offset)
    {
        out.push_back({ino, true, "."});
    }
    if (offset < 2)
    {
        out.push_back({dir.parent, true, ".."});
    }
    constexpr unsigned span = 64;
    const auto& [index, first] = *std::prev(dir.starts.upper_bound(std::max<std::uint64_t>(offset, 2)));
    auto pos = index;
    auto emit = [&](std::uint64_t id, bool folder, const std::string& name)
    {
        if (pos >= offset)
        {
            out.push_back({id, folder, name});
        }
        if (++pos % span == 0)
        {
            dir.starts.try_emplace(pos, name + '\0');
        }
    };
    const auto& names = state_->names;
    auto cursor = names.lower_bound({ino, first});
    auto saved = dir.original.lower_bound(first);
    while (out.size() < span)
    {
        const auto* current = cursor.get();
        const bool live = current && current->parent == ino;
        if (saved != dir.original.end() && (!live || saved->second.first <= current->name))
        {
            ++state_->directory_visits;
            const auto& [name, entry] = *saved++;
            if (!entry.ino)
            {
                break;
            }
            emit(entry.ino, entry.folder, name);
            if (live && current->name <= name)
            {
                cursor = names.lower_bound({ino, name + '\0'});
            }
        }
        else if (live)
        {
            ++state_->directory_visits;
            emit(current->ino, current->directory, current->name);
            cursor.advance();
        }
        else
        {
            break;
        }
    }
    // A short page reached the end of this opening snapshot. Neither
    // a later mutation nor a short FUSE buffer changes its last cookie.
    if (out.size() < span)
    {
        dir.end_cookie = pos;
    }
}

bool logged_session::directory_empty(std::uint64_t ino) const
{
    require(state_->info(ino).directory, errc::invalid, "not a directory");
    return state_->empty(ino);
}

std::vector<std::uint64_t> logged_session::orphans() const
{
    state_->live();
    std::vector<std::uint64_t> result;
    state_->children(
        shora_fs::unlinked,
        [&](const file& f)
        {
            result.push_back(f.ino);
            return true;
        }
    );
    return result;
}

void logged_session::reclaim(std::uint64_t ino)
{
    auto& s = *state_;
    s.writable();
    const auto& f = s.info(ino);
    require(f.parent == shora_fs::unlinked && ino != root, errc::invalid, "expected orphan");
    // The last FORGET can start a fresh group after the named unlink
    // was synced. Give it the normal metadata and commit deadlines.
    state::transaction tx{op::unlink, f};
    tx.time = s.now();
    s.submit(tx);
}

void logged_session::exchange(std::uint64_t first, std::uint64_t second)
{
    auto& s = *state_;
    s.writable();
    const auto& a = s.info(first);
    const auto& b = s.info(second);
    require(first != root && second != root && a.parent && b.parent, errc::invalid, "expected two linked entries");
    if (first == second)
    {
        return;
    }
    state::transaction tx{op::rename, a};
    tx.source = a.parent;
    tx.from = a.name;
    tx.victim = second;
    tx.exchange = true;
    tx.result.parent = b.parent;
    tx.result.name = b.name;
    tx.result.attrs.ctime_ns = tx.time = s.now();
    s.submit(tx);
}

void logged_session::touch_access(std::uint64_t ino)
{
    auto& s = *state_;
    s.check_health();
    if (!s.writer || !s.visible(ino))
    {
        return;
    }
    auto f = s.info(ino);
    auto& a = f.attrs;
    const auto now = s.now();
    constexpr std::int64_t day = 86'400'000'000'000LL;
    if (a.atime_ns <= a.mtime_ns || a.atime_ns <= a.ctime_ns || (now >= INT64_MIN + day && a.atime_ns <= now - day))
    {
        // An actual atime change is a new edit. Re-evaluate it after
        // the provisional direct record and its inode have been published.
        if (s.submitting)
        {
            s.live();
            touch_access(ino);
            return;
        }
        a.atime_ns = now;
        state::transaction tx{op::setattr, f, f.size};
        tx.time = now;
        s.submit(tx);
    }
}

auto logged_session::state::inode::lower_image(std::uint64_t offset) const -> decltype(pages)::const_iterator
{
    const auto it = pages.lower_bound(offset);
    if (it != pages.begin())
    {
        const auto before = std::prev(it);
        if (before->second.direct && offset < before->first + before->second.length)
        {
            return before;
        }
    }
    return it;
}

bool logged_session::state::inode::has_image(std::uint64_t offset) const
{
    const auto it = lower_image(offset);
    return it != pages.end() && it->first <= offset;
}

void logged_session::state::inode::mask(std::uint64_t start, std::uint64_t end, const std::function<void()>& visit)
{
    auto it = holes.lower_bound(start);
    if (it != holes.begin() && std::prev(it)->second >= start)
    {
        --it;
    }
    while (it != holes.end() && it->first <= end)
    {
        start = std::min(start, it->first);
        end = std::max(end, it->second);
        it = holes.erase(it);
        if (visit)
        {
            visit();
        }
    }
    holes.emplace_hint(it, start, end);
}

std::uint64_t logged_session::state::inode::next_boundary(std::uint64_t pos, bool& hole) const
{
    const auto after = holes.upper_bound(pos);
    hole = after != holes.begin() && std::prev(after)->second > pos;
    if (hole)
    {
        return std::prev(after)->second;
    }
    return after == holes.end() ? UINT64_MAX : after->first;
}

bool logged_session::state::mapped(const inode& node, std::uint64_t offset) const
{
    bool hole = false;
    node.next_boundary(offset, hole);
    if (hole || offset >= node.base_end)
    {
        return false;
    }
    const auto& fs = physical(node);
    return fs.tree_mapping(fs.nodes_.at(node.info.ino), offset).has_value();
}

// Count the union of visible mappings and new pages, even for a sparse
// punch spanning terabytes. Never walk the unallocated pages in a gap.
std::uint64_t logged_session::state::allocated(const inode& node, std::uint64_t start, std::uint64_t end)
{
    std::uint64_t bytes = 0;
    const auto limit = std::min(end, node.base_end);
    for (auto pos = start; pos < limit;)
    {
        bool hole = false;
        const auto stop = std::min(limit, node.next_boundary(pos, hole));
        if (!hole)
        {
            const auto& fs = physical(node);
            const auto& item = fs.nodes_.at(node.info.ino);
            const auto& counts = *base->counts_;
            const auto before = fs.tree_stats_.nodes_read;
            // Only the base inode has the verified EOF. The temporary
            // reader's size may already reflect an outstanding clip.
            const auto through =
                !reader && stop == item.info.size ? counts.get(item.tree_root) : fs.tree_bytes(item, stop, counts);
            bytes += through - fs.tree_bytes(item, pos, counts);
            space.range_nodes += fs.tree_stats_.nodes_read - before;
        }
        pos = stop;
    }
    for (auto it = node.lower_image(start); it != node.pages.end() && it->first < end; ++it)
    {
        const auto stop = std::min(end, it->first + std::max(page, it->second.length));
        for (auto pos = std::max(start, it->first); pos < stop; pos += page)
        {
            if (!mapped(node, pos))
            {
                bytes += page;
            }
        }
    }
    valid(bytes <= node.info.allocated);
    return bytes;
}

std::optional<std::uint64_t> logged_session::seek(
    std::uint64_t ino,
    std::uint64_t offset,
    shora_fs::seek_target target
) const
{
    const auto& s = *state_;
    state::inode clean{};
    const auto& node = s.view(ino, clean);
    require(!node.info.directory, errc::invalid, "not a regular file");
    const auto size = node.info.size;
    if (offset >= size)
    {
        return {};
    }
    using kind = shora_fs::seek_target;
    while (offset < size)
    {
        bool hole = false;
        auto stop = std::min(size, node.next_boundary(offset, hole));
        auto image = node.lower_image(aligned(offset));
        if (image != node.pages.end() && image->first <= offset)
        {
            const auto end = image->first + image->second.length;
            hole = offset >= end;
            stop = hole ? image->first + page : end;
        }
        else
        {
            if (image != node.pages.end())
            {
                stop = std::min(stop, image->first);
            }
            if (!hole && offset < node.base_end)
            {
                stop = std::min(stop, node.base_end);
                const auto data = s.physical(node).seek(ino, offset, kind::data);
                hole = data != offset;
                if (!hole && target == kind::data)
                {
                    return offset;
                }
                const auto next = hole ? data : s.physical(node).seek(ino, offset, kind::hole);
                stop = std::min(stop, next.value_or(stop));
            }
            else
            {
                hole = true;
            }
        }
        if (hole == (target == kind::hole))
        {
            return offset;
        }
        valid(stop > offset);
        offset = stop;
    }
    return target == kind::hole ? std::optional(size) : std::nullopt;
}

void logged_session::punch_hole(std::uint64_t ino, std::uint64_t offset, std::uint64_t length)
{
    auto& s = *state_;
    s.writable();
    require(length, errc::invalid, "empty punch");
    require(offset <= INT64_MAX && length <= INT64_MAX - offset, errc::bounds, "file offset overflow");
    state::inode clean{};
    const auto& node = s.view(ino, clean);
    const auto end = std::min(node.info.size, offset + length);
    using kind = shora_fs::seek_target;
    if (seek(ino, offset, kind::data).value_or(end) >= end)
    {
        return;
    }
    state::transaction tx{op::setattr, node.info, node.info.size, offset, end - offset};
    tx.result.attrs.ctime_ns = tx.result.attrs.mtime_ns = tx.time = s.now();
    tx.result.attrs.mode &= ~06000U;
    std::vector<byte_buffer> images;
    std::vector<std::uint64_t> offsets;
    // Only partial pages with surviving data need replacement images.
    for (auto pos : {aligned(offset), aligned(end - 1)})
    {
        const auto first = std::max(pos, offset);
        const auto stop = std::min(pos + page, end);
        if ((!offsets.empty() && offsets.back() == pos) || seek(ino, first, kind::data).value_or(stop) >= stop)
        {
            continue;
        }
        if (first == pos && (stop == pos + page || stop == node.info.size))
        {
            continue;
        }
        auto& image = images.emplace_back(s.read(node, pos, page));
        image.resize(page);
        std::ranges::fill(std::span(image).subspan(first - pos, stop - first), 0);
        offsets.push_back(pos);
    }
    s.submit(tx, images, offsets);
}

void logged_session::zero_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t length, bool keep_size)
{
    state_->writable();
    require(length, errc::invalid, "empty zero range");
    require(offset <= INT64_MAX && length <= INT64_MAX - offset, errc::bounds, "file offset overflow");
    require(!keep_size || offset + length <= state_->info(ino).size, errc::unsupported, "allocation beyond EOF");
    require(length <= 8_MiB, errc::unsupported, "zero range exceeds one write window");
    if (length <= std::min(max_write(), inline_limit))
    {
        write(ino, offset, byte_buffer(length));
        return;
    }
    // ZERO_RANGE must allocate the entire range as one edit. For a
    // range larger than a frame use the ordinary Format 3 operation
    // between two barriers with H = R = D = V and no pending overlay.
    auto& s = *state_;
    require(!s.info(ino).directory, errc::invalid, "not a regular file");
    require(s.records.empty(), errc::no_space, "large zero range needs a drained log");
    s.prepare_native();
    try
    {
        s.base->zero_range(ino, offset, length, keep_size);
    }
    catch (const error& e)
    {
        if (e.code == errc::no_space)
        {
            s.finish_native();
        }
        throw;
    }
    s.finish_native();
}

std::size_t logged_session::copy_range(
    std::uint64_t source,
    std::uint64_t from,
    std::uint64_t dest,
    std::uint64_t to,
    std::size_t length
)
{
    state_->writable();
    const auto& input = state_->info(source);
    require(!input.directory && !state_->info(dest).directory, errc::invalid, "not a regular file");
    require(from <= INT64_MAX && to <= INT64_MAX, errc::bounds, "file offset overflow");
    if (from >= input.size || !length)
    {
        return 0;
    }
    const auto count = std::min<std::uint64_t>(length, input.size - from);
    require(count <= INT64_MAX - to, errc::bounds, "file offset overflow");
    require(source != dest || std::max(from, to) - std::min(from, to) >= count, errc::invalid, "overlapping copy");
    const auto bytes = read(source, from, std::min({count, max_write(), inline_limit}));
    write(dest, to, bytes);
    return bytes.size();
}

std::size_t logged_session::max_write() const
{
    const auto& s = *state_;
    const auto blocks = s.config.segment_bytes / page;
    // Even after draining, the partial floor segment might have no
    // space. Fund N images plus N-1 copies in the next whole segment(s).
    // The first needs a header and at most one extra page for framing.
    const auto copy = copy_bytes(s.config);
    const auto per = (s.config.segment_bytes - page) / copy;
    const auto room = (blocks - 2) * page + (s.config.segments - 2) * per * copy;
    const auto images = std::min({s.ticket_pages, blocks - 2, (room + copy) / (page + copy)});
    if (images > inline_limit / page)
    {
        return std::min(direct_limit, (direct_spans - 1) * s.zone_pages * page);
    }
    return images > 1 ? std::min(inline_limit, (images - 1) * page) : 0;
}

shora_fs::statistics logged_session::usage() const
{
    const auto& s = *state_;
    // Count already reserved credits conservatively during submission.
    s.check_health();
    auto usage = s.disk_usage;
    usage.live = s.visible_bytes;
    usage.used = usage.live;
    usage.free_files = s.space.free_slots / 2;
    usage.files = s.visible_files + usage.free_files;
    const auto free = usage.capacity - std::min(usage.capacity, usage.used);
    // A new page already counts in visible_bytes. A replacement
    // needs a second location until its old mapping can be retired.
    // Uninstalled references, even hidden ones, are still owners.
    const auto held = s.disk_usage.used + (s.referenced + s.capacity_pages - s.space.free_pages) * page;
    usage.reserve = std::min(free, usage.reserve + (held - std::min(held, usage.used)));
    return usage;
}

// With no overlay or outstanding copies the ordinary Format 3
// allocator owns every reference. Preserve H, R and the fence.
void logged_session::state::prepare_native()
{
    writable();
    require(records.empty() && !busy, errc::resource, "native edit needs a drained log");
    installer.reset();
    failed = true;
    if (array->journal_layout().epoch != array->store_.sequence())
    {
        array->recovery_checkpoint();
    }
    while (array->pending_remaps())
    {
        array->step_remap(1_MiB);
    }
    base->writable_ = true;
    base->history_.resize(8192);
}

void logged_session::state::finish_native()
{
    array->flush();
    write_log_fence::verify_checkpoint(*array);
    reset(true);
    limit_frames();
    failed = false;
}

bool logged_session::collect()
{
    auto& s = *state_;
    s.prepare_native();
    const auto progress = s.base->collect();
    s.finish_native();
    return progress;
}
} // namespace tau::shora
