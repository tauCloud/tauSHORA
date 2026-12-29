#include <tau/shora/fs/logged_session.hpp>
#include "../meta/write_log_format.hpp"

#include <bit>

namespace tau::shora
{
namespace
{
namespace wl = write_log;
using op = wl::operation;
using items = std::span<const wl::item>;
constexpr auto page = wl::block_bytes;

std::uint64_t aligned(std::uint64_t offset)
{
    return offset / page * page;
}

void valid(bool condition)
{
    require(condition, errc::corrupt, "invalid shoraFS log transaction");
}

bool zero(std::span<const std::uint8_t> bytes)
{
    return std::ranges::all_of(bytes, [](auto b) { return !b; });
}
} // namespace

struct logged_session::state
{
    struct dirty
    {
        byte_buffer bytes;
        std::uint32_t crc;
        std::uint64_t since;
    };

    struct inode
    {
        file info;
        std::uint64_t base_end = 0;
        std::map<std::uint64_t, dirty> pages{};
    };

    // Only the transaction's logical result crosses the media boundary.
    // Namespace edits set both parent times to the same recorded instant.
    struct transaction
    {
        op type;
        file result;
        std::uint64_t old_size = 0, offset = 0, length = 0;
        std::uint64_t source = 0, victim = 0;
        std::string from{};
        std::int64_t time = 0;

        byte_buffer encode() const;
        static transaction decode(op type, items frame);
    };

    using key = std::pair<std::uint64_t, std::string>;
    std::unique_ptr<stripe_array> array;
    std::unique_ptr<shora_fs> base;
    std::unique_ptr<wl::writer> writer;
    std::function<std::int64_t()> now;
    std::map<std::uint64_t, inode> nodes;
    std::map<key, std::uint64_t> names;
    statistics space;
    mutable bool failed = false;

    void live() const;
    void writable() const;
    const inode& get(std::uint64_t ino) const;
    std::uint64_t find(const key& name) const;
    bool empty(std::uint64_t ino) const;
    byte_buffer read(const inode& node, std::uint64_t offset, std::size_t length) const;
    std::uint64_t allocation(const inode& node, std::uint64_t size) const;
    file add(bool directory, const key& name, std::optional<attributes> initial);
    void remove(bool directory, const key& name);
    void submit(const transaction& tx, const std::vector<byte_buffer>& images = {});
    void apply(std::uint64_t lsn, op type, items frame);
    void namespace_edit(transaction tx, items frame);
    void content(transaction tx, items frame);
    void admit(op type, items frame, std::uint64_t slots, std::uint64_t pages = 0);
    void sync();
};

byte_buffer logged_session::state::transaction::encode() const
{
    encoder e;
    e.u32(1);
    e.u64(result.ino);
    e.u64(result.parent);
    e.string(result.name);
    e.u8(result.directory);
    e.u64(result.size);
    shora_fs::encode_attributes(e, result);
    if (type == op::write || type == op::setattr)
    {
        e.u64(old_size);
        if (type == op::write)
        {
            e.u64(offset);
            e.u64(length);
        }
    }
    else
    {
        e.u64(std::bit_cast<std::uint64_t>(time));
        if (type == op::rename)
        {
            e.u64(source);
            e.string(from);
            e.u64(victim);
        }
    }
    return std::move(e.bytes);
}

logged_session::state::transaction logged_session::state::transaction::decode(op type, items frame)
{
    valid(!frame.empty() && frame.front().type == wl::item_type::metadata && type <= op::rename);
    decoder d{frame.front().bytes};
    require(d.u32() == 1, errc::unsupported, "unknown shoraFS log record");
    transaction tx{type, {}};
    auto& f = tx.result;
    f.ino = d.u64();
    f.parent = d.u64();
    f.name = d.string();
    const auto directory = d.u8();
    valid(directory <= 1);
    f.directory = directory;
    f.size = d.u64();
    valid(f.size <= INT64_MAX && (!f.directory || !f.size));
    shora_fs::decode_attributes(d, f);
    if (type == op::write || type == op::setattr)
    {
        tx.old_size = d.u64();
        if (type == op::write)
        {
            tx.offset = d.u64();
            tx.length = d.u64();
        }
    }
    else
    {
        valid(frame.size() == 1 && f.ino > root && shora_fs::valid_name(f.name));
        tx.time = std::bit_cast<std::int64_t>(d.u64());
        if (type == op::rename)
        {
            tx.source = d.u64();
            tx.from = d.string();
            tx.victim = d.u64();
        }
    }
    d.end();
    return tx;
}

logged_session::logged_session(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    mode access,
    std::optional<std::uint64_t> lost_leg_bytes,
    std::function<std::int64_t()> now
)
    : state_(std::make_unique<state>())
{
    require(access == mode::writable || access == mode::read_only, errc::invalid, "invalid log session mode");
    require(access != mode::writable || now, errc::invalid, "missing session clock");
    auto& s = *state_;
    s.now = std::move(now);
    wl::binding config;
    s.array = write_log_fence::open(members, volume, logs, access == mode::writable, lost_leg_bytes, config);
    s.base = std::make_unique<shora_fs>(*s.array, volume, shora_fs::mode::check);
    const auto& fs = *s.base;
    require(fs.format_version() == 3, errc::unsupported, "write log requires shoraFS Format 3");
    s.nodes.emplace(root, state::inode{fs.root_info_});
    for (const auto& [ino, entry] : fs.nodes_)
    {
        const auto& f = entry.info;
        if (f.parent != shora_fs::unlinked)
        {
            s.nodes.emplace(ino, state::inode{f, f.size});
            s.names.emplace(state::key{f.parent, f.name}, ino);
        }
    }
    s.space.next_inode = fs.next_;
    s.space.free_slots = fs.free_.size() + (fs.limit_ - fs.high_);
    // Reserve an entire empty evacuation zone. No GC, borrowing or
    // prospective frees. Use only empty zones for the inline budget.
    const auto zones = s.array->report_volume(volume);
    const auto empty = std::ranges::count_if(zones, [](const auto& z) { return z.wp == z.start; });
    if (empty > 1)
    {
        s.space.free_pages = checked_mul(empty - 1, fs.zone_capacity_bytes_ / page);
    }
    // Cap both the retained frame index and additional in-memory inodes
    // independently of the supplied device size.
    s.space.free_frames = 16384;
    const auto zero = wl::format_v1::genesis(config);
    const wl::recovery_points points{zero, zero};
    const wl::visitor replay = [&](const auto& point, op type, items frame) { s.apply(point.lsn, type, frame); };
    if (access == mode::writable)
    {
        s.writer = std::make_unique<wl::writer>(config, logs, points, true, replay);
    }
    else if (lost_leg_bytes)
    {
        const auto leg = logs[0] ? 0U : 1U;
        wl::inspect_survivor(config, leg, logs[leg], points, replay);
    }
    else
    {
        wl::inspect(config, logs, points, replay);
    }
    s.space.committed = s.space.visible;
}

logged_session::~logged_session() = default;

void logged_session::state::live() const
{
    require(!failed, errc::io, "logged session needs reassembly");
}

void logged_session::state::writable() const
{
    live();
    require(writer != nullptr, errc::read_only, "read-only logged session");
}

const logged_session::state::inode& logged_session::state::get(std::uint64_t ino) const
{
    live();
    const auto it = nodes.find(ino);
    require(it != nodes.end(), errc::invalid, "missing inode");
    return it->second;
}

std::uint64_t logged_session::state::find(const key& name) const
{
    require(get(name.first).info.directory, errc::invalid, "not a directory");
    const auto it = names.find(name);
    return it == names.end() ? 0 : it->second;
}

bool logged_session::state::empty(std::uint64_t ino) const
{
    const auto it = names.lower_bound({ino, {}});
    return it == names.end() || it->first.first != ino;
}

logged_session::statistics logged_session::stats() const
{
    state_->live();
    return state_->space;
}

std::optional<logged_session::file> logged_session::stat(std::uint64_t ino) const
{
    state_->live();
    const auto it = state_->nodes.find(ino);
    if (it == state_->nodes.end())
    {
        return {};
    }
    return it->second.info;
}

std::optional<logged_session::file> logged_session::lookup(const std::string& name, std::uint64_t parent) const
{
    return stat(state_->find({parent, name}));
}

std::vector<logged_session::file> logged_session::list(std::uint64_t parent) const
{
    require(state_->get(parent).info.directory, errc::invalid, "not a directory");
    std::vector<file> result;
    const auto& names = state_->names;
    for (auto it = names.lower_bound({parent, {}}); it != names.end() && it->first.first == parent; ++it)
    {
        result.push_back(state_->get(it->second).info);
    }
    return result;
}

void logged_session::state::sync()
{
    live();
    if (writer && space.visible != space.committed)
    {
        failed = true;
        try
        {
            space.committed = writer->commit().lsn;
        }
        catch (const error& e)
        {
            throw error(errc::io, e.what());
        }
        failed = false;
    }
}

void logged_session::sync()
{
    state_->sync();
}

// All replacement nodes and payloads exist before append. The media
// writer charges actual frame, segment and PAD bytes atomically. Only
// non-allocating installation remains once it has assigned the LSN.
void logged_session::state::admit(op type, items frame, std::uint64_t slots, std::uint64_t pages)
{
    require(
        space.free_frames && slots <= space.free_slots && pages <= space.free_pages,
        writer ? errc::no_space : errc::corrupt,
        "shoraFS log credits exhausted"
    );
    if (writer)
    {
        try
        {
            writer->append(type, frame);
        }
        catch (const error& e)
        {
            if (e.code != errc::resource)
            {
                throw;
            }
            sync();
            writer->append(type, frame);
        }
    }
    --space.free_frames;
    space.free_slots -= slots;
    space.free_pages -= pages;
    ++space.visible;
}

void logged_session::state::submit(const transaction& tx, const std::vector<byte_buffer>& images)
{
    const auto bytes = tx.encode();
    std::vector<wl::item> frame{{wl::item_type::metadata, bytes}};
    if (!images.empty())
    {
        const auto& pages = get(tx.result.ino).pages;
        auto offset = aligned(tx.type == op::write ? tx.offset : tx.result.size);
        for (const auto& image : images)
        {
            const auto it = pages.find(offset);
            const auto since =
                it == pages.end() ? std::bit_cast<std::uint64_t>(tx.result.attrs.ctime_ns) : it->second.since;
            frame.push_back({wl::item_type::page, image, tx.result.ino, offset, space.visible + 1, since});
            offset += page;
        }
    }
    try
    {
        apply(space.visible + 1, tx.type, frame);
    }
    catch (const error& e)
    {
        // A tree lookup for allocation accounting also reads media.
        // Only a clean pre-admission refusal may leave the view usable.
        if (e.code != errc::no_space && e.code != errc::invalid)
        {
            failed = true;
        }
        throw;
    }
}

void logged_session::state::apply(std::uint64_t lsn, op type, items frame)
{
    valid(lsn == space.visible + 1);
    auto tx = transaction::decode(type, frame);
    if (type == op::write || type == op::setattr)
    {
        content(std::move(tx), frame);
    }
    else
    {
        namespace_edit(std::move(tx), frame);
    }
}

logged_session::file logged_session::state::add(bool directory, const key& name, std::optional<attributes> initial)
{
    writable();
    require(shora_fs::valid_name(name.second) && !find(name), errc::invalid, "invalid or duplicate name");
    require(space.next_inode < UINT64_MAX, errc::no_space, "inode numbers exhausted");
    file f{space.next_inode, 0, name.second, name.first, directory};
    f.attrs = initial.value_or(f.attrs);
    const auto time = now();
    f.attrs.ctime_ns = f.attrs.atime_ns = f.attrs.mtime_ns = time;
    transaction tx{directory ? op::mkdir : op::create, f};
    tx.time = time;
    submit(tx);
    return f;
}

logged_session::file logged_session::create(
    const std::string& name,
    std::uint64_t parent,
    std::optional<attributes> initial
)
{
    return state_->add(false, {parent, name}, initial);
}

logged_session::file logged_session::mkdir(
    const std::string& name,
    std::uint64_t parent,
    std::optional<attributes> initial
)
{
    return state_->add(true, {parent, name}, initial);
}

void logged_session::state::remove(bool directory, const key& name)
{
    writable();
    const auto& f = get(find(name)).info;
    require(f.directory == directory && (!directory || empty(f.ino)), errc::invalid, "invalid removal");
    transaction tx{directory ? op::rmdir : op::unlink, f};
    tx.time = now();
    submit(tx);
}

void logged_session::unlink(const std::string& name, std::uint64_t parent)
{
    state_->remove(false, {parent, name});
}

void logged_session::rmdir(const std::string& name, std::uint64_t parent)
{
    state_->remove(true, {parent, name});
}

void logged_session::rename(const std::string& from, const std::string& to, std::uint64_t parent, std::uint64_t dest)
{
    auto& s = *state_;
    s.writable();
    state::transaction tx{op::rename, s.get(s.find({parent, from})).info};
    if (parent == dest && from == to)
    {
        return;
    }
    require(shora_fs::valid_name(to), errc::invalid, "invalid rename target");
    tx.source = parent;
    tx.from = from;
    tx.victim = s.find({dest, to});
    tx.result.parent = dest;
    tx.result.name = to;
    tx.result.attrs.ctime_ns = tx.time = s.now();
    s.submit(tx);
}

void logged_session::state::namespace_edit(transaction tx, items frame)
{
    auto& f = tx.result;
    const key target{f.parent, f.name};
    const auto found = find(target);
    const bool creating = tx.type == op::create || tx.type == op::mkdir;
    const bool moving = tx.type == op::rename;
    const key source{tx.source, tx.from};
    const auto ino = f.ino;
    const auto parent = f.parent;
    decltype(nodes) added;
    decltype(names) link;
    std::uint64_t slots = 0;
    if (creating || moving)
    {
        link.emplace(target, ino);
        if (f.name.size() > shora_fs::inline_name)
        {
            slots = (f.name.size() - shora_fs::inline_name + shora_fs::more_name - 1) / shora_fs::more_name;
        }
    }
    if (creating)
    {
        valid(
            !found && ino == space.next_inode && ino < UINT64_MAX && !f.size && f.directory == (tx.type == op::mkdir)
            && f.attrs.ctime_ns == tx.time && f.attrs.atime_ns == tx.time && f.attrs.mtime_ns == tx.time
        );
        added.emplace(ino, inode{f});
        slots += 2;
    }
    else
    {
        const auto& old = get(ino).info;
        valid(old.directory == f.directory && old.size == f.size);
        if (moving)
        {
            auto attrs = old.attrs;
            attrs.ctime_ns = tx.time;
            valid(find(source) == ino && found == tx.victim && found != ino && f.attrs == attrs);
            f.allocated = old.allocated;
            const auto code = writer ? errc::invalid : errc::corrupt;
            if (found)
            {
                require(get(found).info.directory == f.directory && empty(found), code, "incompatible rename victim");
            }
            if (f.directory)
            {
                for (auto p = parent; p != root; p = get(p).info.parent)
                {
                    require(p != ino, code, "directory cycle");
                }
            }
        }
        else
        {
            valid(found == ino && f.attrs == old.attrs && f.directory == (tx.type == op::rmdir) && empty(ino));
        }
    }
    admit(tx.type, frame, slots);
    auto stamp = [&](std::uint64_t dir)
    {
        auto& attrs = nodes.at(dir).info.attrs;
        attrs.mtime_ns = attrs.ctime_ns = tx.time;
    };
    stamp(parent);
    if (found)
    {
        nodes.erase(found);
        names.erase(target);
    }
    if (moving)
    {
        stamp(tx.source);
        names.erase(source);
        nodes.at(ino).info = std::move(f);
    }
    if (creating)
    {
        ++space.next_inode;
        nodes.merge(added);
    }
    names.merge(link);
}

byte_buffer logged_session::state::read(const inode& node, std::uint64_t offset, std::size_t length) const
{
    require(!node.info.directory, errc::invalid, "not a regular file");
    if (offset >= node.info.size || !length)
    {
        return {};
    }
    const auto size = std::min<std::uint64_t>(node.info.size - offset, length);
    byte_buffer out(size);
    const auto end = offset + size;
    auto it = node.pages.lower_bound(aligned(offset));
    try
    {
        auto dest = std::span(out);
        while (offset < end)
        {
            const auto next = it == node.pages.end() ? end : std::min(it->first, end);
            if (offset < next)
            {
                if (offset < node.base_end)
                {
                    const auto n = std::min(next, node.base_end) - offset;
                    const auto bytes = base->read(node.info.ino, offset, n);
                    require(bytes.size() == n, errc::io, "short shoraFS base read");
                    std::ranges::copy(bytes, dest.begin());
                }
                dest = dest.subspan(next - offset);
                offset = next;
                continue;
            }
            const auto& value = it->second;
            require(crc32c(value.bytes) == value.crc, errc::io, "damaged logged page");
            const auto n = std::min(page - offset % page, end - offset);
            std::ranges::copy(std::span(value.bytes).subspan(offset % page, n), dest.begin());
            dest = dest.subspan(n);
            offset += n;
            ++it;
        }
    }
    catch (const error&)
    {
        failed = true;
        throw;
    }
    return out;
}

byte_buffer logged_session::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    return state_->read(state_->get(ino), offset, length);
}

void logged_session::write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    auto& s = *state_;
    s.writable();
    const auto& node = s.get(ino);
    require(!node.info.directory, errc::invalid, "not a regular file");
    require(bytes.size() <= inline_limit, errc::unsupported, "direct log writes are unavailable");
    const auto end = checked_add(offset, bytes.size());
    require(end <= INT64_MAX, errc::bounds, "file offset overflow");
    if (bytes.empty())
    {
        return;
    }
    state::transaction tx{op::write, node.info, node.info.size, offset, bytes.size()};
    auto& f = tx.result;
    f.size = std::max(f.size, end);
    f.attrs.ctime_ns = f.attrs.mtime_ns = s.now();
    f.attrs.mode &= ~06000U;
    std::vector<byte_buffer> images;
    for (auto at = aligned(offset); at < end; at += page)
    {
        const auto start = std::max(offset, at);
        const auto n = std::min(at + page, end) - start;
        auto& image = images.emplace_back();
        if (n != page)
        {
            image = s.read(node, at, page);
        }
        image.resize(page);
        std::ranges::copy(bytes.subspan(start - offset, n), std::span(image).subspan(start - at).begin());
    }
    s.submit(tx, images);
}

std::uint64_t logged_session::append(std::uint64_t ino, std::span<const std::uint8_t> bytes)
{
    const auto offset = state_->get(ino).info.size;
    write(ino, offset, bytes);
    return offset;
}

void logged_session::truncate(std::uint64_t ino, std::uint64_t size)
{
    attribute_change change{};
    change.size = size;
    set_attributes(ino, change);
}

void logged_session::set_attributes(std::uint64_t ino, const attribute_change& update)
{
    auto& s = *state_;
    s.writable();
    const auto& node = s.get(ino);
    state::transaction tx{op::setattr, node.info, node.info.size};
    auto& f = tx.result;
    require(!update.size || !f.directory, errc::invalid, "cannot resize directory");
    require(update.size.value_or(0) <= INT64_MAX, errc::bounds, "file offset overflow");
    const auto time = s.now();
    std::vector<byte_buffer> images;
    if (update.size && *update.size != f.size)
    {
        f.size = *update.size;
        f.attrs.mtime_ns = time;
        f.attrs.mode &= ~06000U;
        const auto at = aligned(f.size);
        if (f.size < tx.old_size && f.size != at && node.pages.contains(at))
        {
            auto& boundary = images.emplace_back(s.read(node, at, f.size - at));
            boundary.resize(page);
        }
    }
    shora_fs::apply_attributes(f, update);
    f.attrs.ctime_ns = time;
    s.submit(tx, images);
}

// Count base pages surviving a shrink, then dirty pages in holes. A
// replacement for a clipped final base page still occupies just one page.
std::uint64_t logged_session::state::allocation(const inode& node, std::uint64_t size) const
{
    const auto limit = std::min(size, node.base_end);
    std::uint64_t bytes = 0;
    if (limit)
    {
        base->walk_tree(
            base->nodes_.at(node.info.ino),
            [&](const auto& run)
            {
                if (run.offset < limit)
                {
                    bytes += aligned(std::min(limit, run.end()) - run.offset + page - 1);
                }
            }
        );
    }
    for (const auto& [offset, value] : node.pages)
    {
        if (offset >= size)
        {
            break;
        }
        if (offset >= limit || !base->tree_mapping(base->nodes_.at(node.info.ino), offset))
        {
            bytes += page;
        }
    }
    return bytes;
}

void logged_session::state::content(transaction tx, items frame)
{
    auto& f = tx.result;
    valid(nodes.contains(f.ino));
    auto& node = nodes.at(f.ino);
    const auto& old = node.info;
    valid(old.parent == f.parent && old.name == f.name && old.directory == f.directory && old.size == tx.old_size);
    const bool shrink = f.size < old.size;
    const bool writing = tx.type == op::write;
    auto at = aligned(writing ? tx.offset : f.size);
    if (writing)
    {
        auto expected = old.attrs;
        expected.mtime_ns = expected.ctime_ns = f.attrs.ctime_ns;
        expected.mode &= ~06000U;
        valid(
            !f.directory && tx.length && tx.length <= inline_limit && tx.offset <= INT64_MAX - tx.length
            && f.size == std::max(old.size, tx.offset + tx.length) && f.attrs == expected
        );
        valid(frame.size() == 2 + (tx.offset + tx.length - 1 - at) / page);
    }
    else
    {
        const bool boundary = shrink && at != f.size && node.pages.contains(at);
        valid(frame.size() == (boundary ? 2U : 1U));
    }
    f.allocated = shrink ? allocation(node, f.size) : old.allocated;
    std::uint64_t fresh = 0;
    decltype(node.pages) replacement;
    for (const auto& item : frame.subspan(1))
    {
        valid(
            item.type == wl::item_type::page && item.inode == f.ino && item.offset == at
            && item.user_lsn == space.visible + 1 && item.bytes.size() == page
        );
        const auto it = node.pages.find(at);
        if (it == node.pages.end())
        {
            valid(item.dirty_since == std::bit_cast<std::uint64_t>(f.attrs.ctime_ns));
            ++fresh;
            if (at >= node.base_end || !base->tree_mapping(base->nodes_.at(f.ino), at))
            {
                f.allocated += page;
            }
        }
        else
        {
            valid(item.dirty_since == it->second.since);
        }
        // Check preserved bytes too. Neither a page with another file's
        // prefix nor stale padding at EOF may enter the composed view.
        const auto first = writing ? std::max(at, tx.offset) - at : f.size - at;
        const auto last = writing ? std::min(page, tx.offset + tx.length - at) : page;
        if (!writer && (first || last < page))
        {
            auto previous = read(node, at, page);
            previous.resize(page);
            valid(
                std::ranges::equal(item.bytes.first(first), std::span(previous).first(first))
                && std::ranges::equal(item.bytes.subspan(last), std::span(previous).subspan(last))
            );
        }
        valid(f.size - at >= page || zero(item.bytes.subspan(f.size - at)));
        replacement.emplace(at, dirty{{item.bytes.begin(), item.bytes.end()}, crc32c(item.bytes), item.dirty_since});
        at += page;
    }
    // Two retained slices with proofs and one incoming node. Retain
    // charges after deletion. No future free is needed for admission.
    admit(tx.type, frame, 25 * (fresh + shrink), fresh);
    if (shrink)
    {
        node.base_end = std::min(node.base_end, f.size);
        node.pages.erase(node.pages.lower_bound(f.size), node.pages.end());
    }
    for (const auto& [offset, value] : replacement)
    {
        node.pages.erase(offset);
    }
    node.pages.merge(replacement);
    node.info = std::move(f);
}
} // namespace tau::shora
