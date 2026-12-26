#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
namespace
{
constexpr std::size_t max_anchors = 4096, window = 8192;
} // namespace

void shora_fs::read_index::add(std::uint64_t ino, std::uint32_t slot)
{
    // Thin in place by rank, not inode number. Deleted inodes leave gaps.
    if (count % stride == 0)
    {
        if (anchors.empty())
        {
            anchors.reserve(max_anchors);
        }
        if (anchors.size() == max_anchors)
        {
            for (std::size_t i = 1; i < max_anchors / 2; ++i)
            {
                anchors[i] = anchors[2 * i];
            }
            anchors.resize(max_anchors / 2);
            stride *= 2;
        }
        anchors.push_back({ino, slot});
    }
    ++count;
}

std::optional<shora_fs::inode> shora_fs::cold_inode(const read_index& index, std::uint64_t ino) const
{
    const auto it = std::ranges::upper_bound(index.anchors, ino, std::greater<>{}, &read_index::anchor::ino);
    if (it == index.anchors.begin())
    {
        return {};
    }
    const auto& start = *std::prev(it);
    auto previous = next_;
    auto slot = start.slot;
    for (std::size_t i = 0; i < index.stride && slot != none; ++i)
    {
        auto item = decode_inode(slot, previous);
        require(i || item.info.ino == start.ino, errc::corrupt, "changed inode anchor");
        if (item.info.ino == ino)
        {
            return item;
        }
        if (item.info.ino < ino)
        {
            break;
        }
    }
    return {};
}

void shora_fs::validate_bounded(read_index& index)
{
    validate_trees(true);
    // Every live slot has been checked for unique ownership. Reuse two
    // disjoint bits per directory (inode and required attribute slot)
    // for visiting and connected. No recursive stack or depth limit.
    auto& bits = free_.words;
    std::ranges::fill(bits, 0);
    const auto seen = [&](std::uint32_t slot) { return bits.at(slot / 64) & (1ULL << (slot % 64)); };
    const auto set = [&](std::uint32_t slot) { bits.at(slot / 64) |= 1ULL << (slot % 64); };
    const auto connect = [&](std::uint64_t first)
    {
        for (const bool finish : {false, true})
        {
            for (auto parent = first; parent != root;)
            {
                const auto item = require_value(cold_inode(index, parent), errc::corrupt, "missing directory");
                require(item.info.directory, errc::corrupt, "missing directory");
                if (seen(item.names.attrs))
                {
                    break;
                }
                if (finish)
                {
                    set(item.names.attrs);
                }
                else
                {
                    require(!seen(item.slot), errc::corrupt, "directory cycle");
                    set(item.slot);
                }
                parent = item.info.parent;
            }
        }
    };

    // Keep the smallest remaining keys in each pass. The largest admitted
    // key can only decrease once the window fills, so every occurrence of
    // a final window member was considered. No hash or prefix equality.
    using name = std::pair<std::uint64_t, std::string>;
    std::optional<name> after;
    std::size_t checked = 0;
    while (checked < index.count)
    {
        ++index.passes;
        std::set<name> keys;
        auto previous = next_;
        auto connected = root;
        for (auto slot = head_; slot != none;)
        {
            auto item = decode_inode(slot, previous);
            auto& f = item.info;
            if (!checked)
            {
                require(
                    valid_name(f.name) && f.size <= INT64_MAX && (!f.directory || !f.size),
                    errc::corrupt,
                    "bad file"
                );
                if (connected != f.parent)
                {
                    connect(f.parent);
                    connected = f.parent;
                }
            }
            name current{f.parent, std::move(f.name)};
            if ((after && current <= *after) || (keys.size() == window && current > *keys.rbegin()))
            {
                continue;
            }
            require(keys.insert(std::move(current)).second, errc::corrupt, "duplicate file");
            if (keys.size() > window)
            {
                keys.erase(std::prev(keys.end()));
            }
        }
        require(!keys.empty() && keys.size() <= index.count - checked, errc::corrupt, "changed inode count");
        checked += keys.size();
        after = *keys.rbegin();
    }
    free_ = {};
}

shora_fs::bounded_reader::bounded_reader(stripe_array& array, std::string volume)
    : fs_(array, std::move(volume), mode::check, 0, 3, {}, nullptr, &index_)
{
}

shora_fs::file shora_fs::bounded_reader::describe(inode item) const
{
    fs_.walk_tree(
        item,
        [&](const extent& run) { item.info.allocated = checked_add(item.info.allocated, run.physical()); }
    );
    return std::move(item.info);
}

std::optional<shora_fs::file> shora_fs::bounded_reader::stat(std::uint64_t ino) const
{
    fs_.require_live();
    if (ino == root)
    {
        return fs_.root_info_;
    }
    if (auto item = fs_.cold_inode(index_, ino))
    {
        return describe(std::move(*item));
    }
    return {};
}

std::optional<shora_fs::file> shora_fs::bounded_reader::lookup(std::string_view name, std::uint64_t parent) const
{
    const auto directory = stat(parent);
    require(directory && directory->directory, errc::invalid, "not a directory");
    auto previous = fs_.next_;
    for (auto slot = fs_.head_; slot != none;)
    {
        auto item = fs_.decode_inode(slot, previous);
        if (item.info.parent == parent && item.info.name == name)
        {
            return describe(std::move(item));
        }
    }
    return {};
}

void shora_fs::bounded_reader::visit(const std::function<void(const file&)>& fn) const
{
    fs_.require_live();
    auto previous = fs_.next_;
    for (auto slot = fs_.head_; slot != none;)
    {
        fn(describe(fs_.decode_inode(slot, previous)));
    }
}

byte_buffer shora_fs::bounded_reader::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    fs_.require_live();
    const auto item = require_value(fs_.cold_inode(index_, ino), errc::invalid, "missing file");
    require(!item.info.directory, errc::invalid, "not a regular file");
    if (!length || offset >= item.info.size)
    {
        return {};
    }
    const auto bytes = std::min<std::uint64_t>(length, item.info.size - offset);
    require(bytes <= max_read, errc::bounds, "bounded read is too large");
    return fs_.read_tree(item, offset, offset + bytes);
}
} // namespace tau::shora
