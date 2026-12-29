#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <iostream>

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using gap = shora_fs::history_gap;
constexpr auto page = 4_KiB;
constexpr auto vol = "files";

struct entry
{
    std::string name;
    byte_buffer data;
    std::vector<gap> missing{};
    std::int64_t atime = 0;
};

using tree = std::map<std::uint64_t, entry>;

struct image
{
    tree head;
    std::map<std::uint64_t, tree> points;
    std::size_t slots = 1;

    bool matches(const shora_fs& fs) const
    {
        if (fs.entry_count() != head.size() || fs.stats().history_slots != slots
            || fs.list_points().size() != points.size())
        {
            return false;
        }
        for (const auto& [ino, file] : head)
        {
            const auto f = fs.stat(ino);
            if (!f || (file.name.empty() ? f->parent != 0 : f->name != file.name || f->parent != 1)
                || (file.atime && f->attrs.atime_ns != file.atime) || fs.read(ino, 0, SIZE_MAX) != file.data)
            {
                return false;
            }
        }
        for (auto cut : fs.list_points())
        {
            if (!points.contains(cut.id))
            {
                return false;
            }
            const auto& names = points.at(cut.id);
            const auto view = fs.open_point(cut.id);
            if (view.list().size() != names.size())
            {
                return false;
            }
            for (const auto& [ino, f] : names)
            {
                const auto old = view.lookup("/" + f.name);
                if (!old || old->ino != ino || old->size != f.data.size() || (f.atime && old->attrs.atime_ns != f.atime)
                    || view.missing(ino) != f.missing)
                {
                    return false;
                }
                std::size_t pos = 0;
                auto compare = [&](auto stop)
                {
                    return std::ranges::equal(
                        view.read(ino, pos, stop - pos),
                        std::span(f.data).subspan(pos, stop - pos)
                    );
                };
                for (const auto& g : f.missing)
                {
                    if (!compare(g.first))
                    {
                        return false;
                    }
                    rejects([&] { view.read(ino, g.first, 1); });
                    pos = g.end;
                }
                if (!compare(f.data.size()))
                {
                    return false;
                }
            }
        }
        return true;
    }
};

enum class operation
{
    sample,
    split,
    checkpoint,
    stripes,
    append,
    hole,
    rename,
    attributes,
    punch,
    shrink,
    exchange,
    replace,
    orphan,
    write_hidden,
    reclaim,
    unlink,
    evict,
    shadow,
    reset
};

struct scenario
{
    operation op;
    v9_rig base{{raid_layout::mirror, 2}, 12, 32_MiB, {4096, 1024, 1024, 0, 0}};
    image before, after;

    explicit scenario(operation action)
        : op(action)
    {
        auto a = base.create(8, 16_KiB);
        a->create_volume(vol, 8);
        shora_fs fs(*a, vol, mode::format, 384, 4, shora_fs::history_options{op == operation::evict ? 4U : 1024U});
        const auto x = fs.create("x").ino;
        auto& data = before.head[x].data;
        before.head[x].name = "x";
        if (op == operation::shadow)
        {
            data.resize(513 * page);
            for (std::size_t at = 0; at < data.size(); at += 2 * page)
            {
                auto part = std::span(data).subspan(at, page);
                std::ranges::fill(part, at / page + 1);
                fs.write(x, at, part);
            }
        }
        else
        {
            data.resize(op == operation::stripes ? 2_MiB : 3 * page, 4);
            fs.write(x, 0, data);
        }
        if (op == operation::hole)
        {
            fs.truncate(x, 7 * page);
            data.resize(7 * page);
        }
        if (op == operation::attributes)
        {
            fs.set_attributes(x, {.uid = {}, .gid = {}, .mode = {}, .atime_ns = 1, .mtime_ns = {}});
            before.head[x].atime = 1;
        }
        const auto y = fs.create("y").ino;
        fs.write(y, 0, byte_buffer(page, 8));
        before.head[y] = {"y", byte_buffer(page, 8)};
        const auto id = fs.sample(1).id;
        before.points[id] = before.head;
        if (op == operation::write_hidden || op == operation::reclaim)
        {
            fs.unlink("x", 1, true);
            before.head[x].name.clear();
            before.slots += 4;
        }
        if (op == operation::reset || op == operation::evict)
        {
            fs.write(x, page, byte_buffer(page, 7));
            std::ranges::fill(std::span(data).subspan(page, page), 7);
            before.slots += 3;
        }
        fs.sync();
        a->checkpoint();
        after = before;
        auto& out = after.head[x];
        switch (op)
        {
            case operation::sample:
                after.points[id + 1] = after.head;
                ++after.slots;
                break;
            case operation::stripes:
                std::ranges::fill(std::span(out.data).subspan(page, 128_KiB), 7);
                after.slots += 3;
                break;
            case operation::append:
                out.data.resize(4 * page, 7);
                after.slots += 2;
                break;
            case operation::hole:
                std::ranges::fill(std::span(out.data).subspan(4 * page, page), 7);
                after.slots += 3;
                break;
            case operation::rename:
                out.name = "z";
                after.slots += 4;
                break;
            case operation::attributes:
                out.atime = 2;
                after.slots += 2;
                break;
            case operation::checkpoint:
            case operation::split:
            case operation::write_hidden:
                std::ranges::fill(std::span(out.data).subspan(page, page), 7);
                after.slots += op == operation::write_hidden ? 1 : 3;
                break;
            case operation::punch:
                std::ranges::fill(std::span(out.data).subspan(10, 2 * page), 0);
                after.slots += 3;
                break;
            case operation::shrink:
                out.data.resize(page + 13);
                after.slots += 3;
                break;
            case operation::exchange:
                std::swap(out.name, after.head[y].name);
                after.slots += 6;
                break;
            case operation::replace:
                out.name = "y";
                after.head.erase(y);
                after.slots += 7;
                break;
            case operation::orphan:
                out.name.clear();
                after.slots += 4;
                break;
            case operation::reclaim:
            case operation::unlink:
            case operation::shadow:
                after.head.erase(x);
                after.slots += op == operation::reclaim ? 1 : op == operation::unlink ? 5 : 261;
                break;
            case operation::evict:
                after.points.clear();
                after.points[id + 2] = after.head;
                after.slots = 1;
                break;
            case operation::reset:
                after.points.at(id).at(x).missing = {{page, 2 * page, gap::cause::reset}};
                break;
        }
    }

    void apply(shora_fs& fs) const
    {
        switch (op)
        {
            case operation::sample:
            case operation::evict:
                fs.sample(2);
                break;
            case operation::stripes:
                fs.write(2, page, byte_buffer(128_KiB, 7));
                break;
            case operation::append:
                fs.write(2, 3 * page, byte_buffer(page, 7));
                break;
            case operation::hole:
                fs.write(2, 4 * page, byte_buffer(page, 7));
                break;
            case operation::rename:
                fs.rename("x", "z");
                break;
            case operation::attributes:
                fs.set_attributes(2, {.uid = {}, .gid = {}, .mode = {}, .atime_ns = 2, .mtime_ns = {}});
                break;
            case operation::checkpoint:
            case operation::split:
            case operation::write_hidden:
                fs.write(2, page, byte_buffer(page, 7));
                break;
            case operation::punch:
                fs.punch_hole(2, 10, 2 * page);
                break;
            case operation::shrink:
                fs.truncate(2, page + 13);
                break;
            case operation::exchange:
                fs.exchange(2, 3);
                break;
            case operation::replace:
                fs.rename("x", "y");
                break;
            case operation::orphan:
                fs.unlink("x", 1, true);
                break;
            case operation::reclaim:
                fs.reclaim(2);
                break;
            case operation::unlink:
            case operation::shadow:
                fs.unlink("x");
                break;
            case operation::reset:
                check(fs.collect(), "expected victim");
                break;
        }
        fs.sync();
    }

    std::size_t run(std::optional<fault_plan> plan) const
    {
        v9_rig live(base);
        auto& scheduler = *live.metadata.scheduler;
        bool interrupt = false;
        array_options options;
        // An atomic index edit has no torn RAM representation. Cut on
        // either side. Member commands exercise real tear/drop semantics.
        options.test_hook = [&](std::string_view site, std::uint64_t)
        {
            if (site == "history.before")
            {
                if (auto fault = scheduler.next("history edit"))
                {
                    if (fault->fault == fault_kind::crash_before || fault->fault == fault_kind::dropped)
                    {
                        throw power_cut_event();
                    }
                    interrupt = true;
                }
            }
            if (site == "history.after" && interrupt)
            {
                throw power_cut_event();
            }
            return op == operation::checkpoint && site == "commit.fits";
        };
        auto a = live.open(true, options);
        shora_fs fs(*a, vol, mode::mount);
        auto start = scheduler.events;
        if (plan)
        {
            scheduler.plan = plan;
            scheduler.plan->event += start;
        }
        try
        {
            apply(fs);
            check(!plan && after.matches(fs), "missed history cut or unexpected result");
        }
        catch (const power_cut_event&)
        {
            check(plan.has_value(), "unexpected history cut");
        }
        const auto sites = scheduler.events - start;
        for (auto policy :
             {power_cut_policy::drop_all,
              power_cut_policy::persist_all,
              power_cut_policy::prefix,
              power_cut_policy::random_subset})
        {
            auto disk = live.fork(policy, sites + 19);
            auto cold = disk.open(false);
            shora_fs recovered(*cold, vol, mode::check);
            check(
                after.matches(recovered) || (plan && before.matches(recovered)),
                "mixed history edit after power cut"
            );
        }
        return sites;
    }
};
} // namespace

void shorafs_history_cuts()
{
    std::size_t total = 0;
    for (auto op :
         {operation::sample,
          operation::split,
          operation::checkpoint,
          operation::stripes,
          operation::append,
          operation::hole,
          operation::rename,
          operation::attributes,
          operation::punch,
          operation::shrink,
          operation::exchange,
          operation::replace,
          operation::orphan,
          operation::write_hidden,
          operation::reclaim,
          operation::unlink,
          operation::evict,
          operation::shadow,
          operation::reset})
    {
        scenario s(op);
        const auto sites = s.run({});
        check(sites > 0, "empty history fault trace");
        std::cout << "  operation=" << static_cast<unsigned>(op) << " sites=" << sites << '\n';
        total += sites;
        for (auto kind : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            for (std::size_t i = 0; i < sites; ++i)
            {
                s.run(fault_plan{i, kind, 511});
            }
        }
    }
    std::cout << "  " << total << " sites x 4 faults x 4 cache policies = " << total * 16 << " recoveries\n";
}
} // namespace tau::shora::test
