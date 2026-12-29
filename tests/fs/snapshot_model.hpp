#pragma once
// RFC 0048. A byte stands for one page. Fixed files and short vectors
// replace the two AVL trees so that a test can inspect every edge at a cut.
#include <tau/shora/base/base.hpp>

#include <algorithm>
#include <array>
#include <deque>
#include <map>

namespace tau::shora::test::snapshots
{
constexpr unsigned files = 3;
constexpr unsigned pages = 8;
constexpr unsigned zones = 4;
constexpr unsigned capacity = 32;
constexpr unsigned slots = 96;

struct edge
{
    unsigned slot = 0;
    unsigned offset = 0;
    unsigned object = 0;
};

struct location
{
    unsigned zone = 0;
    unsigned generation = 0;
    std::size_t start = 0;
    std::size_t length = 0;
    std::uint32_t crc = 0;
};

enum class kind
{
    root,
    file,
    object
};

struct node
{
    kind type{};
    std::vector<edge> children;
    location data{};
    unsigned refs = 0;
    unsigned object = 0;
};

struct graph
{
    std::map<unsigned, node> nodes{{1, {kind::root, std::vector<edge>(files), {}, 1}}};
    std::map<unsigned, unsigned> roots{{0, 1}}; // View zero is the writable head.
    unsigned last_view = 0;
    unsigned last_object = 0;
    std::deque<unsigned> pending;
    std::array<std::size_t, zones> live{};

    const std::vector<edge>& file(unsigned view, unsigned ino) const
    {
        static const std::vector<edge> empty;
        const auto id = nodes.at(roots.at(view)).children.at(ino).slot;
        return id ? nodes.at(id).children : empty;
    }
};

struct zone
{
    unsigned generation = 1;
    byte_buffer bytes;
};

struct image
{
    graph index;
    std::array<zone, zones> bands{};

    std::span<const std::uint8_t> read(const location& at) const
    {
        const auto& z = bands.at(at.zone);
        require(
            at.generation == z.generation && at.start < z.bytes.size() && at.length
                && at.length <= z.bytes.size() - at.start,
            errc::corrupt,
            "stale object"
        );
        auto data = std::span(z.bytes).subspan(at.start, at.length);
        require(crc32c(data) == at.crc, errc::corrupt, "bad object checksum");
        return data;
    }

    byte_buffer contents(unsigned view, unsigned ino) const
    {
        byte_buffer out;
        for (auto link : index.file(view, ino))
        {
            out.push_back(link.slot ? read(index.nodes.at(link.slot).data)[link.offset] : 0);
        }
        return out;
    }

    // Rebuild counts from the roots and the retirement frontier. A second
    // incoming edge counts, but does not duplicate the target's children.
    void audit() const
    {
        std::map<unsigned, unsigned> refs;
        std::array<std::size_t, zones> live{};
        std::array<std::array<bool, capacity>, zones> claimed{};
        auto visit = [&](auto&& self, unsigned id) -> void
        {
            const auto& n = index.nodes.at(id);
            if (n.type == kind::object)
            {
                const auto& at = n.data;
                read(at);
                for (std::size_t i = 0; i < at.length; ++i)
                {
                    auto& used = claimed.at(at.zone).at(at.start + i);
                    require(!used, errc::corrupt, "object overlap");
                    used = true;
                }
                live[at.zone] += at.length;
            }
            for (auto link : n.children)
            {
                if (!link.slot)
                {
                    continue;
                }
                const auto& child = index.nodes.at(link.slot);
                require(
                    (n.type == kind::root && child.type == kind::file)
                        || (n.type == kind::file && child.type == kind::object && link.object == child.object
                            && link.offset < child.data.length),
                    errc::corrupt,
                    "bad edge"
                );
                if (++refs[link.slot] == 1)
                {
                    self(self, link.slot);
                }
            }
        };
        for (auto [view, root] : index.roots)
        {
            require(index.nodes.at(root).type == kind::root, errc::corrupt, "bad view");
            if (++refs[root] == 1)
            {
                visit(visit, root);
            }
        }
        for (auto id : index.pending)
        {
            require(refs.emplace(id, 0).second, errc::corrupt, "duplicate retirement");
            visit(visit, id);
        }
        require(refs.size() == index.nodes.size() && live == index.live, errc::corrupt, "lost node or live space");
        for (auto [id, count] : refs)
        {
            require(index.nodes.at(id).refs == count, errc::corrupt, "bad reference count");
        }
    }

    void reset(unsigned source)
    {
        audit();
        require(!index.live.at(source), errc::resource, "zone still owned");
        // One durable native release. Physical erasure is outside the model.
        auto& z = bands.at(source);
        ++z.generation;
        z.bytes.clear();
    }
};

class edit
{
    image& disk_;
    graph next_;
    unsigned destination_ = 0;
    byte_buffer append_;

    void drop(unsigned id)
    {
        auto& count = next_.nodes.at(id).refs;
        require(count, errc::corrupt, "reference underflow");
        if (!--count)
        {
            next_.pending.push_back(id);
        }
    }

    void reserve() const
    {
        require(next_.nodes.size() + next_.roots.size() - 1 < slots, errc::no_space, "metadata full");
    }

    unsigned add(node n)
    {
        reserve();
        unsigned id = 1;
        while (next_.nodes.contains(id))
        {
            ++id;
        }
        for (auto child : n.children)
        {
            if (child.slot)
            {
                ++next_.nodes.at(child.slot).refs;
            }
        }
        next_.nodes.emplace(id, std::move(n));
        return id;
    }

    void replace(unsigned ino, unsigned file)
    {
        const auto old = next_.roots.at(0);
        auto links = next_.nodes.at(old).children;
        links.at(ino) = {file};
        next_.roots.at(0) = add({kind::root, std::move(links), {}, 1});
        drop(old);
    }

    location stage(unsigned dest, std::span<const std::uint8_t> bytes)
    {
        const auto& z = disk_.bands.at(dest);
        require(bytes.size() <= capacity - z.bytes.size(), errc::no_space, "no tail");
        destination_ = dest;
        append_.assign(bytes.begin(), bytes.end());
        next_.live[dest] += bytes.size();
        return {dest, z.generation, z.bytes.size(), bytes.size(), crc32c(bytes)};
    }

    void splice(unsigned ino, unsigned offset, std::span<const edge> input)
    {
        require(offset <= pages && input.size() <= pages - offset, errc::bounds, "file too large");
        auto links = next_.file(0, ino);
        links.resize(std::max(links.size(), offset + input.size()));
        std::ranges::copy(input, links.begin() + offset);
        replace(ino, add({kind::file, std::move(links)}));
    }

public:
    explicit edit(image& disk)
        : disk_(disk)
        , next_(disk.index)
    {
    }

    void write(unsigned ino, unsigned offset, const byte_buffer& bytes, unsigned dest)
    {
        require(!bytes.empty(), errc::invalid, "empty object");
        // Slots can be reused after retirement. Relocation preserves the object ID.
        const auto object = ++next_.last_object;
        const auto slot = add({kind::object, {}, stage(dest, bytes), 0, object});
        std::vector<edge> links;
        links.reserve(bytes.size());
        for (unsigned i = 0; i < bytes.size(); ++i)
        {
            links.push_back({slot, i, object});
        }
        splice(ino, offset, links);
    }

    void clone(unsigned view, unsigned src, unsigned dst)
    {
        require(view || src != dst, errc::invalid, "same file");
        replace(dst, next_.nodes.at(next_.roots.at(view)).children.at(src).slot);
    }

    void clone_range(unsigned view, unsigned src, unsigned first, unsigned dst, unsigned offset, unsigned count)
    {
        const auto& input = next_.file(view, src);
        require(first <= input.size() && offset <= pages, errc::invalid, "invalid clone offset");
        const auto length = count ? count : input.size() - first;
        if (!length)
        {
            return;
        }
        require(
            length <= input.size() - first && length <= pages - offset
                && (view || src != dst || first + length <= offset || offset + length <= first),
            errc::invalid,
            "invalid clone range"
        );
        splice(dst, offset, std::span(input).subspan(first, length));
    }

    void snapshot(unsigned view)
    {
        reserve();
        require(view > next_.last_view, errc::invalid, "reused view");
        next_.last_view = view;
        const auto root = next_.roots.at(0);
        next_.roots.emplace(view, root);
        ++next_.nodes.at(root).refs;
    }

    void erase(unsigned view)
    {
        require(view && next_.roots.contains(view), errc::invalid, "missing snapshot");
        drop(next_.roots.at(view));
        next_.roots.erase(view);
    }

    void reap()
    {
        require(!next_.pending.empty(), errc::invalid, "empty queue");
        const auto id = next_.pending.front();
        next_.pending.pop_front();
        const auto& n = next_.nodes.at(id);
        require(!n.refs, errc::corrupt, "retiring live node");
        for (auto child : n.children)
        {
            if (child.slot)
            {
                drop(child.slot);
            }
        }
        if (n.type == kind::object)
        {
            next_.live.at(n.data.zone) -= n.data.length;
        }
        next_.nodes.erase(id);
    }

    void move(unsigned source, unsigned dest)
    {
        require(source != dest, errc::invalid, "same zone");
        for (auto& [id, n] : next_.nodes)
        {
            if (n.type == kind::object && n.data.zone == source)
            {
                next_.live.at(source) -= n.data.length;
                n.data = stage(dest, disk_.read(n.data));
                return;
            }
        }
        throw error(errc::invalid, "no victim");
    }

    // A crash can leave any prefix of the append as garbage. Only the
    // single index publication makes the new locations and counts visible.
    template <class Cut>
    void publish(Cut cut)
    {
        for (auto value : append_)
        {
            disk_.bands[destination_].bytes.push_back(value);
            cut();
        }
        disk_.index = std::move(next_);
    }
};
} // namespace tau::shora::test::snapshots
