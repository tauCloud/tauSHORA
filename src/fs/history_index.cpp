#include "history.hpp"

#include <algorithm>
#include <bit>

namespace tau::shora
{
namespace
{
std::uint64_t rounded(std::uint64_t size)
{
    return (size + 4095) / 4096 * 4096;
}

} // namespace

// Follow successively longer versions. Jump links are cut IDs, never
// pointers into a pruned prefix. A new maximum needs no mass deletion.
void shora_fs::catalogue::readers::add(const file& f, std::uint64_t cut, const readers* base)
{
    if (!f.size)
    {
        return;
    }
    const auto& index = base ? *base : *this;
    const auto size = rounded(f.size);
    ends[{f.ino, size}] = cut;
    jump node{size};
    node.up.front() = index.latest(f.ino, size);
    for (std::size_t level = 1; level < node.up.size() && node.up[level - 1]; ++level)
    {
        const auto prev = index.chain.find({f.ino, node.up[level - 1]});
        if (prev == index.chain.end())
        {
            break;
        }
        node.up[level] = prev->second.up[level - 1];
    }
    chain.emplace(stamp{f.ino, cut}, node);
}

void shora_fs::catalogue::readers::remove(const file& f, std::uint64_t cut)
{
    const stamp key{f.ino, rounded(f.size)};
    auto it = ends.find(key);
    if (it != ends.end() && it->second == cut)
    {
        ends.erase(it);
    }
    chain.erase({f.ino, cut});
}

void shora_fs::catalogue::readers::install(readers& added)
{
    for (const auto& [key, cut] : added.ends)
    {
        ends.erase(key);
    }
    ends.merge(added.ends);
    chain.merge(added.chain);
}

std::uint64_t shora_fs::catalogue::readers::latest(std::uint64_t ino, std::uint64_t pos) const
{
    auto it = chain.upper_bound({ino, UINT64_MAX});
    if (it == chain.begin() || std::prev(it)->first.first != ino)
    {
        return 0;
    }
    --it;
    if (pos < it->second.end)
    {
        return it->first.second;
    }
    for (auto level = it->second.up.size(); level;)
    {
        const auto id = it->second.up[--level];
        if (id)
        {
            const auto earlier = chain.find({ino, id});
            if (earlier != chain.end() && earlier->second.end <= pos)
            {
                it = earlier;
            }
        }
    }
    const auto id = it->second.up.front();
    return chain.contains({ino, id}) ? id : 0;
}

void shora_fs::catalogue::readers::split(std::uint64_t ino, std::uint64_t pos, std::uint64_t& end) const
{
    const auto it = ends.upper_bound({ino, pos});
    if (it != ends.end() && it->first.first == ino)
    {
        end = std::min(end, it->first.second);
    }
}

void shora_fs::catalogue::intervals::update(const undo& u, bool insert)
{
    auto change = [&](auto& index, std::uint64_t at)
    {
        const key k{u.ino, at, u.death};
        if (insert)
        {
            index.insert(k);
        }
        else
        {
            index.erase(k);
        }
    };
    auto pos = u.run.offset;
    const auto end = pos + u.run.physical();
    change(edges, pos);
    change(edges, end + 1); // Distinguish adjacent slices with the same death.
    while (pos < end)
    {
        const auto length = std::min(std::bit_floor(end - pos), pos ? pos & (~pos + 1) : end);
        change(blocks, pos + std::countr_zero(length / page));
        pos += length;
    }
}

std::uint64_t shora_fs::catalogue::intervals::covering(
    std::uint64_t ino,
    std::uint64_t pos,
    std::uint64_t cut,
    statistics* work
) const
{
    std::uint64_t result = cut == UINT64_MAX ? 0 : UINT64_MAX;
    for (unsigned level = 0; level <= 11; ++level)
    {
        const auto bytes = page << level;
        const auto at = pos / bytes * bytes + level;
        if (work)
        {
            ++work->history_probes;
        }
        auto it = blocks.upper_bound({ino, at, cut});
        if (cut == UINT64_MAX)
        {
            if (it == blocks.begin())
            {
                continue;
            }
            --it;
        }
        if (it != blocks.end() && std::get<0>(*it) == ino && std::get<1>(*it) == at)
        {
            const auto death = std::get<2>(*it);
            result = cut == UINT64_MAX ? std::max(result, death) : std::min(result, death);
        }
    }
    return result;
}

void shora_fs::catalogue::intervals::split(std::uint64_t ino, std::uint64_t pos, std::uint64_t& end) const
{
    const auto it = edges.upper_bound({ino, pos + 1, UINT64_MAX});
    if (it != edges.end() && std::get<0>(*it) == ino)
    {
        end = std::min(end, std::get<1>(*it) / page * page);
    }
}

void shora_fs::catalogue::account(const shora_fs& fs, const undo& u, bool add)
{
    if (u.hole)
    {
        return;
    }
    auto& zone = payload[u.run.lba / fs.zone_length_];
    if (add && u.run.generation > zone.generation)
    {
        zone = {u.run.generation, 0};
    }
    if (zone.generation == u.run.generation)
    {
        if (add)
        {
            zone.bytes += u.run.physical();
        }
        else
        {
            zone.bytes -= u.run.physical();
        }
    }
}
} // namespace tau::shora
