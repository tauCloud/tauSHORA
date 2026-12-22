#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>
#include <set>

namespace tau::shora
{
namespace
{
constexpr std::uint32_t page = 4096, per_file = shora_fs::max_bytes / page;
constexpr auto keys = shora_fs::max_files * per_file;
constexpr unsigned arena = 384;

bool valid_name(const std::string& name)
{
    return !name.empty() && name.size() <= 255 && name != "." && name != ".." && name.find('/') == std::string::npos
           && name.find('\0') == std::string::npos;
}

std::uint32_t blocks(std::uint64_t size)
{
    return static_cast<std::uint32_t>((size + page - 1) / page);
}
} // namespace

shora_fs::shora_fs(stripe_array& array, std::string volume, mode access)
    : array_(array)
    , volume_(std::move(volume))
    , index_("fs/" + volume_)
    , lease_(array.acquire_volume(volume_))
    , writable_(access != mode::check)
    , sectors_(page / array.block_size())
{
    require(sectors_ && sectors_ * array.block_size() == page, errc::unsupported, "incompatible sector size");
    require(!array.has_index("block/" + volume_), errc::invalid, "translated backing volume");
    const auto zones = array.report_volume(volume_);
    for (const auto& z : zones)
    {
        require(
            z.capacity % sectors_ == 0 && z.length % sectors_ == 0 && z.wp % sectors_ == 0,
            errc::unsupported,
            "unaligned filesystem zone"
        );
        if (access == mode::format)
        {
            require(z.state == zone_state::empty && z.wp == z.start, errc::invalid, "format needs an empty volume");
        }
    }
    if (access == mode::format && !array.has_index(index_))
    {
        array.create_index(volume_, index_, keys, arena, lease_);
    }
    require(
        array.has_index(index_) && array.index_limit(index_) == keys && array.index_stats(index_).total_pages == arena,
        errc::invalid,
        "missing or incompatible shoraFS index"
    );
    require(!writable_ || array.index_writable(index_), errc::read_only, "filesystem requires a writable array");
    if (access == mode::format)
    {
        require(
            array.index_context(index_).empty() && !array.index_stats(index_).entries,
            errc::invalid,
            "already formatted"
        );
        publish(root_);
        sync();
    }
    load();
}

byte_buffer shora_fs::encode(const directory& dir) const
{
    encoder e;
    e.string("shoraFS");
    e.u32(1);
    e.string(volume_);
    e.u64(dir.transaction);
    e.u64(dir.next);
    e.u32(dir.files.size());
    for (const auto& [i, f] : dir.files)
    {
        e.u32(i);
        e.u64(f.ino);
        e.u64(f.size);
        e.string(f.name);
    }
    return frame(e.bytes);
}

void shora_fs::load()
{
    auto raw = array_.index_context(index_);
    auto bytes = unframe(raw);
    decoder d{bytes};
    require(d.string() == "shoraFS" && d.u32() == 1 && d.string() == volume_, errc::corrupt, "wrong shoraFS root");
    directory dir;
    dir.transaction = d.u64();
    dir.next = d.u64();
    const auto count = d.u32();
    require(dir.transaction && dir.next >= 2 && count <= max_files, errc::corrupt, "invalid directory header");
    std::set<std::uint64_t> inodes;
    std::set<std::uint64_t> addresses;
    std::set<std::string> names;
    for (unsigned n = 0; n < count; ++n)
    {
        const auto i = d.u32();
        file f{d.u64(), d.u64(), d.string()};
        require(
            i < max_files && dir.files.emplace(i, f).second && f.ino >= 2 && f.ino < dir.next && f.size <= max_bytes
                && valid_name(f.name) && inodes.insert(f.ino).second && names.insert(f.name).second,
            errc::corrupt,
            "invalid directory entry"
        );
    }
    d.end();
    require(encode(dir) == raw, errc::corrupt, "noncanonical directory");
    root_ = std::move(dir);
    for (const auto& [i, f] : root_.files)
    {
        for (unsigned j = 0; j < blocks(f.size); ++j)
        {
            std::uint64_t lba;
            auto contents = block(i, j, lba);
            require(addresses.insert(lba).second, errc::corrupt, "duplicate live data address");
            if (j + 1 == blocks(f.size) && f.size % page)
            {
                require(
                    std::ranges::all_of(std::span(contents).subspan(f.size % page), [](auto byte) { return !byte; }),
                    errc::corrupt,
                    "nonzero bytes beyond EOF"
                );
            }
        }
    }
    require(addresses.size() == array_.index_stats(index_).entries, errc::corrupt, "unreachable block mapping");
}

byte_buffer shora_fs::block(std::uint32_t i, std::uint32_t number, std::uint64_t& address) const
{
    auto value = require_value(array_.index_get(index_, i * per_file + number), errc::corrupt, "missing file block");
    decoder d{value};
    address = d.u64();
    auto generation = d.u64();
    require(
        d.u64() == root_.files.at(i).ino && d.u32() == number && address % sectors_ == 0,
        errc::corrupt,
        "misdirected file block"
    );
    const auto zone = array_.report_volume_zone(volume_, address / array_.report_volume_zone(volume_, 0).length);
    require(
        generation == zone.generation && address >= zone.start && address < zone.wp && zone.wp - address >= sectors_,
        errc::corrupt,
        "stale or unwritten file block"
    );
    auto data = array_.read_volume(volume_, address, sectors_);
    require(data.size() == page && crc32c(data) == d.u32(), errc::corrupt, "bad file block checksum");
    return data;
}

void shora_fs::publish(
    directory next,
    std::span<const change> changes,
    std::span<const std::uint8_t> data,
    std::uint64_t lba
)
{
    require(writable_, errc::read_only, "read-only filesystem");
    next.transaction = checked_add(root_.transaction, 1);
    auto context = encode(next);
    if (data.empty())
    {
        array_.index_apply(volume_, index_, changes, context, lease_);
    }
    else
    {
        stripe_array::index_update update{index_, changes, std::move(context)};
        array_.write_volume(volume_, lba, data, lease_, &update);
    }
    root_ = std::move(next);
}

std::vector<shora_fs::file> shora_fs::list() const
{
    std::vector<file> files;
    files.reserve(root_.files.size());
    for (const auto& item : root_.files)
    {
        files.push_back(item.second);
    }
    return files;
}

std::optional<shora_fs::file> shora_fs::lookup(const std::string& name) const
{
    for (const auto& item : root_.files)
    {
        if (item.second.name == name)
        {
            return item.second;
        }
    }
    return {};
}

std::uint32_t shora_fs::slot(std::uint64_t ino) const
{
    for (const auto& [i, f] : root_.files)
    {
        if (f.ino == ino)
        {
            return i;
        }
    }
    throw error(errc::invalid, "unknown inode");
}

shora_fs::file shora_fs::create(const std::string& name)
{
    require(valid_name(name) && !lookup(name), errc::invalid, "invalid or duplicate name");
    require(root_.files.size() < max_files, errc::no_space, "directory full");
    auto next = root_;
    unsigned i = 0;
    while (next.files.contains(i))
    {
        ++i;
    }
    file out{next.next, 0, name};
    next.next = checked_add(next.next, 1);
    next.files.emplace(i, out);
    publish(std::move(next));
    return out;
}

std::vector<shora_fs::change> shora_fs::clear(std::uint32_t i) const
{
    std::vector<change> changes;
    const auto count = blocks(root_.files.at(i).size);
    changes.reserve(count);
    for (unsigned j = 0; j < count; ++j)
    {
        changes.push_back({i * per_file + j, {}});
    }
    return changes;
}

void shora_fs::truncate_zero(std::uint64_t ino)
{
    auto i = slot(ino);
    auto next = root_;
    next.files.at(i).size = 0;
    publish(std::move(next), clear(i));
}

void shora_fs::unlink(const std::string& name)
{
    const auto i = slot(require_value(lookup(name), errc::invalid, "missing file").ino);
    auto next = root_;
    next.files.erase(i);
    publish(std::move(next), clear(i));
}

void shora_fs::rename(const std::string& from, const std::string& to)
{
    require(valid_name(to), errc::invalid, "invalid target");
    const auto i = slot(require_value(lookup(from), errc::invalid, "missing source").ino);
    if (from == to)
    {
        return;
    }
    auto next = root_;
    std::vector<change> removed;
    if (auto victim = lookup(to))
    {
        auto old = slot(victim->ino);
        removed = clear(old);
        next.files.erase(old);
    }
    next.files.at(i).name = to;
    publish(std::move(next), removed);
}

byte_buffer shora_fs::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    const auto i = slot(ino);
    const auto size = root_.files.at(i).size;
    if (offset >= size || !length)
    {
        return {};
    }
    const auto end = offset + std::min<std::uint64_t>(length, size - offset);
    byte_buffer out;
    out.reserve(end - offset);
    while (offset < end)
    {
        std::uint64_t address;
        auto bytes = block(i, offset / page, address);
        const auto n = std::min<std::uint64_t>(page - offset % page, end - offset);
        const auto part = std::span(bytes).subspan(offset % page, n);
        out.insert(out.end(), part.begin(), part.end());
        offset += n;
    }
    return out;
}

void shora_fs::write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require(writable_, errc::read_only, "read-only filesystem");
    const auto i = slot(ino);
    require(offset <= max_bytes && bytes.size() <= max_bytes - offset, errc::bounds, "file size limit");
    if (bytes.empty())
    {
        return;
    }
    auto next = root_;
    auto& size = next.files.at(i).size;
    const auto first = std::min(size, offset) / page;
    const auto end = offset + bytes.size();
    const auto count = blocks(end) - first;
    byte_buffer data(count * page);
    // Preserve the edges, never the old contents of a reused directory slot.
    for (auto j = first; j < blocks(size) && j < first + count; ++j)
    {
        if (j * page < offset || (j + 1) * page > end)
        {
            std::uint64_t address;
            auto old = block(i, j, address);
            std::ranges::copy(old, std::span(data).subspan((j - first) * page).begin());
        }
    }
    std::ranges::copy(bytes, std::span(data).subspan(offset - first * page).begin());
    size = std::max(size, end);

    // Preflight every zone before the first append. A failed multi-zone
    // transaction can consume space but cannot expose part of a new mapping.
    struct piece
    {
        std::uint64_t lba;
        std::span<const std::uint8_t> bytes;
    };

    std::vector<piece> plan;
    std::vector<change> changes;
    changes.reserve(count);
    auto left = std::span<const std::uint8_t>(data);
    for (const auto& zone : array_.report_volume(volume_))
    {
        if (left.empty())
        {
            break;
        }
        const auto n = std::min<std::uint64_t>(left.size() / page, (zone.start + zone.capacity - zone.wp) / sectors_);
        if (!n)
        {
            continue;
        }
        plan.push_back({zone.wp, left.first(n * page)});
        for (std::uint64_t j = 0; j < n; ++j)
        {
            auto number = first + changes.size();
            encoder e;
            e.u64(zone.wp + j * sectors_);
            e.u64(zone.generation);
            e.u64(ino);
            e.u32(number);
            e.u32(crc32c(left.subspan(j * page, page)));
            paged_index::index_payload payload{};
            require(e.bytes.size() == payload.size(), errc::corrupt, "invalid block reference size");
            std::ranges::copy(e.bytes, payload.begin());
            changes.push_back({std::uint64_t{i} * per_file + number, payload});
        }
        left = left.subspan(n * page);
    }
    require(left.empty(), errc::no_space, "no free data blocks");
    if (plan.size() == 1)
    {
        publish(std::move(next), changes, data, plan.front().lba);
    }
    else
    {
        for (const auto& part : plan)
        {
            array_.write_volume(volume_, part.lba, part.bytes, lease_);
        }
        array_.flush();
        publish(std::move(next), changes);
    }
}

void shora_fs::sync()
{
    require(writable_, errc::read_only, "read-only filesystem");
    array_.flush();
}
} // namespace tau::shora
