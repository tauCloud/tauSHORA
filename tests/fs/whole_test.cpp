#include "../support/cases.hpp"
#include "../support/v9.hpp"
#include "whole_model.hpp"

#include <charconv>
#include <chrono>
#include <numeric>
#include <sstream>

namespace tau::shora::test
{
namespace
{
using namespace whole;
constexpr auto volume = "files";
using mode = shora_fs::mode;
using indices = std::vector<unsigned>;
using states = std::vector<model>;
using clock = std::chrono::steady_clock;

struct config
{
    id seed;
    unsigned part;
    bool full = part % 2;
    unsigned version = part / 2 == 1 ? 4U : 3U;
    bool logged = part / 2 == 2;
    bool buffered = part / 2 == 3;
    raid_config raid{
        std::array{raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6}[seed % 4],
        4
    };
};

struct totals
{
    id runs = 0, operations = 0, cuts = 0, degraded = 0, no_space = 0, relocated = 0, steps = 0, points = 0, keeps = 0,
       releases = 0;

    void report() const
    {
        std::cout << "runs=" << runs << " ops=" << operations << " cuts=" << cuts << " degraded=" << degraded
                  << " ENOSPC=" << no_space << " relocated_bytes=" << relocated << " drain_steps=" << steps
                  << " points=" << points << " keeps=" << keeps << " releases=" << releases << '\n';
    }
};

struct dice
{
    std::mt19937_64 rng;

    explicit dice(id seed)
        : rng(seed)
    {
    }

    id roll(id n)
    {
        return rng() % n;
    }

    id pick(const std::vector<id>& list)
    {
        return list.at(roll(list.size()));
    }

    id offset(id size, bool far = false)
    {
        if (far && !roll(16))
        {
            return (id{1} << 42) + roll(8192) - 4096;
        }
        return pick({0, 4095, 4096, 4097, 65535, roll(96_KiB), roll(size + 1), size, size ? size - 1 : 0});
    }

    id length()
    {
        return pick({1, 2, 4095, 4096, 4097, 8192, roll(65537), 1 + roll(16384)});
    }
};

byte_buffer payload(id seed, id count)
{
    std::mt19937_64 rng(seed);
    byte_buffer out(count);
    for (id i = 0; i < count; i += 8)
    {
        auto word = rng();
        std::memcpy(out.data() + i, &word, std::min<id>(8, count - i));
    }
    return out;
}

array_options tiny()
{
    array_options options;
    options.stripe_cache_bytes = 4096;
    options.index_cache_pages = 1;
    return options;
}

using log_pair = std::array<std::shared_ptr<memory_device>, 2>;

struct disk
{
    v9_rig rig;
    log_pair logs{};

    explicit disk(const config& c, model& m)
        : rig(c.raid, c.full ? 20 : 10, 32_MiB, {4096, c.full ? 8U : 32U, c.full ? 8U : 32U, 0, 0})
    {
        const auto zones = c.full ? 16U : 6U;
        {
            auto a = rig.create(zones, 4096, tiny());
            a->create_volume(volume, zones);
            std::optional<shora_fs::history_options> policy;
            if (c.version == 4)
            {
                policy = shora_fs::history_options{96};
            }
            shora_fs fs(*a, volume, mode::format, 128, c.version, policy);
            if (c.full)
            {
                const auto zone = fs.stats().capacity / zones;
                check(fs.create("fill").ino == m.next, "fill inode");
                auto& f = m.nodes.emplace(m.next++, node{root, "fill", false, {}}).first->second;
                for (unsigned i = 0; i < zones - 2; ++i)
                {
                    auto data = payload(c.seed + i, zone);
                    fs.write(2, i * zone, data);
                    f.bytes.put(i * zone, data);
                }
                check(fs.stats().live == zone * (zones - 2), "short prefill");
            }
            fs.sync();
        }
        rig.restart();
        if (c.logged)
        {
            for (unsigned i = 0; i < 2; ++i)
            {
                logs[i] = std::make_shared<memory_device>(
                    std::make_shared<media_image>("log-" + std::to_string(i), 512_KiB),
                    rig.metadata.scheduler
                );
            }
            write_log_fence::bind(members(), volume, devices());
        }
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    write_log::devices devices() const
    {
        return {logs[0], logs[1]};
    }

    disk(const disk& live, id seed, bool lose_all)
        : rig(live.rig)
    {
        dice random(seed);
        auto policy = [&]
        { return lose_all ? power_cut_policy::drop_all : static_cast<power_cut_policy>(random.roll(4)); };
        for (unsigned i = 0; i < rig.media.size(); ++i)
        {
            live.rig.metadata.simulated[i]->cut_into(*rig.metadata.media[i], policy(), device_seed(seed, 0, i));
            live.rig.simulated[i]->data.cut_into(*rig.media[i], policy(), device_seed(seed, 1, i));
        }
        for (unsigned i = 0; i < 2 && live.logs[i]; ++i)
        {
            logs[i] = std::make_shared<memory_device>(
                live.logs[i]->crash_image(policy(), device_seed(seed, 2, i)),
                rig.metadata.scheduler
            );
        }
    }

    void verify(const states& possible)
    {
        auto compare = [&](const auto& fs)
        {
            const char* diff = nullptr;
            for (const auto& expected : possible)
            {
                diff = difference(fs, expected);
                if (!diff)
                {
                    return;
                }
            }
            throw std::runtime_error(std::string("recovery outside allowed prefix: ") + diff);
        };
        if (logs[0])
        {
            logged_session fs(members(), volume, devices(), logged_session::mode::read_only);
            fs.check();
            compare(fs);
        }
        else
        {
            auto a = rig.open(false, tiny());
            shora_fs fs(*a, volume, mode::check);
            compare(fs);
        }
    }
};

// Each step owns its random stream. Removing other steps keeps these
// choices, resolving operands against the remaining files and directories.
struct request
{
    const config& c;
    model& m;
    totals& counts;
    std::ostringstream& trace;
    dice random;
    bool syncing = false;
    std::vector<id> dirs{root}, files{}, linked{}, orphans{}, empty{}, all{root};

    request(const config& cfg, model& state, totals& stats, std::ostringstream& stream, unsigned index)
        : c(cfg)
        , m(state)
        , counts(stats)
        , trace(stream)
        , random(c.seed ^ (0x9e3779b97f4a7c15ULL * (index + 1)))
    {
        trace << index << " ";
        for (const auto& [ino, f] : m.nodes)
        {
            if (ino == root || (c.full && ino == 2))
            {
                continue;
            }
            all.push_back(ino);
            (f.directory ? dirs : files).push_back(ino);
            (f.parent ? linked : orphans).push_back(ino);
            if (f.directory
                && std::ranges::none_of(m.nodes, [&](const auto& entry) { return entry.second.parent == ino; }))
            {
                empty.push_back(ino);
            }
        }
    }

    std::string name()
    {
        auto result = std::string("n") + std::to_string(random.roll(24));
        if (!random.roll(9))
        {
            result.resize(255, 'x');
        }
        return result;
    }

    id find(id dir, const std::string& key) const
    {
        for (const auto& [ino, f] : m.nodes)
        {
            if (f.parent == dir && f.name == key)
            {
                return ino;
            }
        }
        return 0;
    }

    template <class Fs>
    void add(Fs& fs, bool directory)
    {
        const auto parent = random.pick(dirs);
        const auto key = name();
        const attrs a{static_cast<unsigned>(random.roll(128)), 23, directory ? 02750U : 06754U};
        trace << (directory ? "mkdir " : "create ") << parent << "/" << key << " ino=" << m.next;
        auto create = [&] { return directory ? fs.mkdir(key, parent, a) : fs.create(key, parent, a); };
        if (find(parent, key))
        {
            rejects(create);
            return;
        }
        check(create().ino == m.next, "creation inode");
        m.nodes.emplace(m.next++, node{parent, key, directory, a});
        m.nodes.at(parent).changed();
    }

    template <class Fs>
    void remove(Fs& fs, bool directory)
    {
        id ino = random.pick(directory ? empty : linked);
        auto& f = m.nodes.at(ino);
        if (f.directory && std::ranges::find(empty, ino) == empty.end())
        {
            trace << "rmdir nonempty " << ino;
            rejects([&] { fs.rmdir(f.name, f.parent); });
            return;
        }
        const bool held = !f.directory && random.roll(2);
        trace << (f.directory ? "rmdir " : held ? "unlink open " : "unlink ") << ino;
        if (f.directory)
        {
            fs.rmdir(f.name, f.parent);
        }
        else
        {
            fs.unlink(f.name, f.parent, held);
        }
        m.nodes.at(f.parent).changed();
        m.drop(ino, held);
    }

    template <class Fs>
    void rename(Fs& fs, id op)
    {
        const auto ino = random.pick(linked);
        auto& f = m.nodes.at(ino);
        const auto& other = m.nodes.at(random.pick(linked));
        const bool exchange = op == 2;
        const bool replace = exchange || random.roll(2);
        const auto parent = replace ? other.parent : random.pick(dirs);
        const auto key = replace ? other.name : name();
        const auto victim = find(parent, key);
        const bool held = victim && !f.directory && random.roll(2);
        trace
            << (exchange ? "exchange "
                : op     ? "noreplace "
                         : "rename ")
            << ino << " to " << parent << "/" << key << " victim=" << victim << " hold=" << held;
        if (op == 1 && victim)
        {
            // NOREPLACE is a frontend lookup under the same guard.
            check(fs.lookup(key, parent).value().ino == victim, "noreplace lookup");
            return;
        }
        auto move = [&]
        {
            if (exchange)
            {
                fs.exchange(ino, victim);
            }
            else
            {
                fs.rename(f.name, key, f.parent, parent, held);
            }
        };
        if (victim == ino)
        {
            move();
            return;
        }
        if (below(m.nodes, parent, ino) || (exchange && below(m.nodes, f.parent, victim))
            || (!exchange && victim
                && (m.nodes.at(victim).directory != f.directory
                    || (f.directory && std::ranges::find(empty, victim) == empty.end()))))
        {
            rejects(move);
            return;
        }
        move();
        m.nodes.at(f.parent).changed();
        m.nodes.at(parent).changed();
        if (exchange)
        {
            auto& target = m.nodes.at(victim);
            target.name = f.name;
            target.parent = f.parent;
        }
        else if (victim)
        {
            m.drop(victim, held);
        }
        f.name = key;
        f.parent = parent;
    }

    template <class Fs>
    void change(Fs& fs)
    {
        const auto ino = random.pick(all);
        auto& f = m.nodes.at(ino);
        auto& a = f.attr;
        const auto t = -1 - static_cast<std::int64_t>(random.roll(100000));
        shora_fs::attribute_change update{};
        if (random.roll(2))
        {
            update.mode = static_cast<unsigned>(random.roll(010000));
            update.atime_ns = t;
            update.mtime_ns = t - 1;
            trace << "chmod+utimens " << ino << " mode=" << *update.mode << " time=" << t;
        }
        else
        {
            update.uid = static_cast<unsigned>(random.roll(2000));
            update.gid = static_cast<unsigned>(random.roll(2000));
            trace << "chown " << ino << " " << *update.uid << " " << *update.gid;
        }
        fs.set_attributes(ino, update);
        if (update.mode)
        {
            a.mode = *update.mode;
            a.atime_ns = t;
            a.mtime_ns = t - 1;
        }
        else
        {
            a.uid = *update.uid;
            a.gid = *update.gid;
            if (!f.directory)
            {
                a.mode &= ~06000U;
            }
        }
    }

    template <class Fs>
    void content(Fs& fs, id op)
    {
        const auto ino = c.full && !random.roll(6) && op < 5 ? 2 : random.pick(files);
        auto& f = m.nodes.at(ino);
        auto& bytes = f.bytes;
        const auto size = bytes.size;
        const auto pos = random.offset(size, c.version == 3 && op < 5);
        const auto len = random.length();
        if (op < 7)
        {
            const bool append = op >= 5;
            const auto at = append ? size : pos;
            const auto n = !c.logged && !random.roll(16) ? 128_KiB : len;
            const auto seed = random.rng();
            const auto data = payload(seed, n);
            trace << (append ? "append " : "write ") << ino << " at=" << at << " size=" << n << " data=" << seed;
            if constexpr (std::is_same_v<Fs, logged_session>)
            {
                if (append)
                {
                    check(fs.append(ino, data) == size, "append offset");
                }
                else
                {
                    fs.write(ino, at, data);
                }
            }
            else
            {
                fs.write(ino, at, data);
            }
            bytes.put(at, data);
            if (n)
            {
                f.changed();
            }
        }
        else if (op < 9)
        {
            const auto end = op == 7 ? random.roll(size + 1) : pos;
            trace << "truncate " << ino << " " << end;
            fs.truncate(ino, end);
            if (end < size)
            {
                bytes.clear(end, size); // NOLINT(readability-suspicious-call-argument) New and old size.
            }
            bytes.size = end;
            if (end != size)
            {
                f.changed();
            }
        }
        else if (op == 9)
        {
            const auto length = len + 1;
            trace << "punch " << ino << " at=" << pos << " size=" << length;
            const auto data = fs.seek(ino, pos, shora_fs::seek_target::data);
            fs.punch_hole(ino, pos, length);
            if (data && *data < pos + length)
            {
                f.changed();
            }
            bytes.clear(pos, pos + length);
        }
        else if (op == 10)
        {
            const bool keep = random.roll(2) && pos + len + 1 <= size;
            trace << "zero " << ino << " at=" << pos << " size=" << len + 1 << " keep=" << keep;
            fs.zero_range(ino, pos, len + 1, keep);
            bytes.put(pos, byte_buffer(len + 1));
            f.changed();
        }
        else if (op < 13)
        {
            const auto src = random.pick(files);
            const auto& input = m.nodes.at(src).bytes;
            const auto from = random.roll(input.size + 1);
            const auto n = std::min(len, input.size - from);
            trace << "copy " << src << " at=" << from << " to " << ino << " at=" << pos << " size=" << len;
            auto copy = [&] { return fs.copy_range(src, from, ino, pos, len); };
            if (src == ino && std::max(pos, from) - std::min(pos, from) < n)
            {
                rejects(copy);
                return;
            }
            const auto done = copy();
            check(done <= n && (done || !n), "copy count");
            bytes.put(pos, input.read(from, done));
            if (done)
            {
                f.changed();
            }
        }
        else
        {
            trace << "read " << ino << " at=" << pos << " size=" << len;
            check(fs.read(ino, pos, len) == bytes.read(pos, len), "range read");
        }
        if (ino != 2 || !c.full)
        {
            check(same_bytes(fs, ino, bytes), "edited file bytes");
        }
    }

    bool versions(shora_fs& fs, id op)
    {
        if (op == 0 || linked.empty())
        {
            const auto stamp = static_cast<std::int64_t>(random.roll(100000) + 1);
            trace << "point " << stamp;
            const auto point = fs.sample(stamp);
            check(point.time_ns == stamp && !m.points.contains(point.id), "point id");
            m.points[point.id] = std::make_shared<snapshot>(snapshot{root, scope(m.nodes, root)});
            ++counts.points;
        }
        else if (!m.keeps.empty() && (op == 2 || m.keeps.size() >= 3))
        {
            auto it = std::next(m.keeps.begin(), static_cast<std::ptrdiff_t>(random.roll(m.keeps.size())));
            trace << "release " << it->first;
            fs.release(it->first);
            m.keeps.erase(it);
            ++counts.releases;
        }
        else
        {
            id point = 0;
            const auto ino = random.pick(linked);
            if (!m.points.empty() && random.roll(2) && m.points.rbegin()->second->nodes.contains(ino))
            {
                point = m.points.rbegin()->first;
            }
            const auto& nodes = point ? m.points.at(point)->nodes : m.nodes;
            trace << "keep " << ino << " point=" << point;
            const auto result = fs.keep(point, ino);
            if (!result.kept)
            {
                check(point && !result.missing.empty(), "failed current keep");
                return false;
            }
            check(result.kept->ino == ino && !m.keeps.contains(result.kept->id), "keep descriptor");
            m.keeps[result.kept->id] = std::make_shared<snapshot>(snapshot{ino, scope(nodes, ino)});
            ++counts.keeps;
        }
        return true;
    }

    template <class Fs>
    bool run(Fs& fs, stripe_array* array)
    {
        const auto op = random.roll(36);
        if (files.empty() || (op == 14 && files.size() < 12))
        { // NOLINT(bugprone-branch-clone) The order gives each operation its weight.
            add(fs, false);
        }
        else if (op < 14)
        {
            content(fs, op);
        }
        else if (op == 15 && dirs.size() < 6)
        {
            add(fs, true);
        }
        else if (op == 16 && !empty.empty())
        {
            remove(fs, true);
        }
        else if ((op == 17 || files.size() >= 12) && !linked.empty())
        {
            remove(fs, false);
        }
        else if (!orphans.empty() && (op == 18 || linked.empty()))
        {
            auto ino = random.pick(orphans);
            trace << "close " << ino;
            fs.reclaim(ino);
            m.nodes.erase(ino);
        }
        else if (op >= 19 && op <= 21 && !linked.empty())
        {
            rename(fs, op - 19);
        }
        else if (op == 22 || op == 23)
        {
            change(fs);
        }
        else if (op >= 24 && op <= 26)
        {
            if (op == 24)
            {
                trace << "fsync " << random.pick(files);
            }
            if (op == 25)
            {
                trace << "fsyncdir " << random.pick(dirs);
            }
            if (op == 26)
            {
                trace << "sync";
            }
            syncing = true;
            fs.sync();
            return true;
        }
        else if (op == 27 || op == 28)
        {
            trace << "collect";
            if constexpr (std::is_same_v<Fs, logged_session>)
            {
                fs.drain();
            }
            fs.collect();
            return c.logged;
        }
        else if (op == 29)
        {
            trace << "scrub";
            if constexpr (std::is_same_v<Fs, logged_session>)
            {
                fs.audit();
            }
            else
            {
                array->scrub();
                return !c.buffered;
            }
        }
        else if (op == 30 || op == 31 || op == 32)
        {
            if constexpr (std::is_same_v<Fs, logged_session>)
            {
                auto pages = 1 + random.roll(8);
                trace << "drain_step " << pages << " force=" << (op != 30);
                fs.drain_step(pages, op != 30);
                ++counts.steps;
                return true;
            }
            else
            {
                if (c.version == 4)
                {
                    return versions(fs, op - 30);
                }
                trace << "maintain";
                fs.maintain();
            }
        }
        else if (op == 33)
        {
            if constexpr (std::is_same_v<Fs, logged_session>)
            {
                trace << "drain";
                fs.drain();
                return true;
            }
            else
            {
                trace << "checkpoint";
                array->checkpoint();
            }
        }
        else if (op == 34 || linked.empty())
        {
            add(fs, false);
        }
        else
        {
            content(fs, random.roll(13));
        }
        return false;
    }
};

// Reservoir sample one actual persistence event. Keep the candidate
// states *before* advancing the acknowledgement floor for that request.
struct cut
{
    id priority = UINT64_MAX;
    unsigned index = 0;
    std::size_t relative = 0;
    states allowed;
    std::string event;

    void select(const simulation_scheduler& scheduler, std::size_t start, unsigned step, id seed, const states& choices)
    {
        dice random(seed + step * 0x2545f4914f6cdd1dULL);
        for (auto i = start; i < scheduler.events; ++i)
        {
            const auto score = random.rng();
            if (score < priority)
            {
                priority = score;
                index = step;
                relative = i - start;
                allowed = choices;
                event = scheduler.trace.at(i);
            }
        }
    }
};

struct trial
{
    config cfg;
    totals& counts;
    std::ostringstream trace;
    cut site{};
    bool replay = false;

    void arm(simulation_scheduler& scheduler, unsigned step)
    {
        if (replay && step == site.index)
        {
            dice random(cfg.seed);
            scheduler.plan = fault_plan{
                scheduler.events + site.relative,
                static_cast<fault_kind>(random.roll(4)),
                1 + random.roll(4096)
            };
        }
    }

    // Dirty pages may drain in a different order from submission. Give
    // each a distinct destination and allow every subset at this sync.
    void staged_cut(shora_fs& fs, model& m, simulation_scheduler& scheduler)
    {
        trace << "staged overwrites\n";
        id ino = 0;
        try
        {
            ino = fs.create("stage").ino;
            m.nodes.at(root).changed();
            check(ino == m.next++, "stage inode");
            m.nodes.emplace(ino, node{root, "stage", false, {}});
            fs.truncate(ino, 12_KiB);
        }
        catch (const error& e)
        {
            if (e.code != errc::no_space)
            {
                throw;
            }
            ++counts.no_space;
            return;
        }
        m.nodes.at(ino).bytes.size = 12_KiB;
        fs.sync();
        states choices{m};
        dice random(cfg.seed);
        for (unsigned i = 0; i < 3; ++i)
        {
            const auto pos = id{i} * 4096 + random.roll(2048);
            auto data = payload(random.rng(), 2048);
            trace << "write " << ino << " at=" << pos << " size=2048\n";
            try
            {
                fs.write(ino, pos, data);
            }
            catch (const error& e)
            {
                if (e.code != errc::no_space)
                {
                    throw;
                }
                ++counts.no_space;
                continue;
            }
            auto old = choices;
            for (auto& version : old)
            {
                version.nodes.at(ino).bytes.put(pos, data);
                choices.push_back(std::move(version));
            }
        }
        m = choices.back();
        const auto start = scheduler.events;
        arm(scheduler, UINT_MAX);
        trace << "sync\n";
        fs.sync();
        if (!replay)
        {
            site.select(scheduler, start, UINT_MAX, cfg.seed, choices);
        }
    }

    template <class Fs>
    void exercise(disk& live, Fs& fs, stripe_array* array, model& m, const indices& sequence)
    {
        auto& scheduler = *live.rig.metadata.scheduler;
        states choices{m};
        for (unsigned index : sequence)
        {
            const auto start = scheduler.events;
            arm(scheduler, index);
            bool barrier = false;
            request call(cfg, m, counts, trace, index);
            try
            {
                barrier = call.run(fs, array);
            }
            catch (const error& e)
            {
                // Space is refused at admission. A sync that cannot place
                // an accepted write would lose it.
                if (e.code != errc::no_space || call.syncing)
                {
                    throw;
                }
                ++counts.no_space;
                trace << " ENOSPC";
            }
            trace << '\n';
            if constexpr (std::is_same_v<Fs, shora_fs>)
            {
                if (cfg.version == 4)
                {
                    // Cached points expire oldest first under pressure.
                    const auto points = fs.list_points();
                    while (m.points.size() > points.size())
                    {
                        m.points.erase(m.points.begin());
                    }
                    check(
                        points.size() == m.points.size()
                            && (points.empty() || points.front().id == m.points.begin()->first),
                        "history FIFO"
                    );
                }
            }
            if (const auto* diff = difference(fs, m, index % 19 == 0 || barrier))
            {
                throw std::runtime_error(std::string("live ") + diff);
            }
            if (!replay && !cfg.buffered)
            {
                choices.push_back(m);
                site.select(scheduler, start, index, cfg.seed, choices);
                if (barrier)
                {
                    choices = {m};
                }
            }
        }
        trace << "sync\n";
        auto start = scheduler.events;
        arm(scheduler, UINT_MAX - 1);
        fs.sync();
        if (!cfg.buffered && !replay)
        {
            site.select(scheduler, start, UINT_MAX - 1, cfg.seed, choices);
        }
        if constexpr (std::is_same_v<Fs, shora_fs>)
        {
            if (cfg.buffered)
            {
                staged_cut(fs, m, scheduler);
            }
            counts.relocated += fs.stats().relocated;
        }
        if (const auto* diff = difference(fs, m))
        {
            throw std::runtime_error(std::string("final ") + diff);
        }
    }

    void execute(disk& live, model& m, const indices& sequence)
    {
        if (cfg.logged)
        {
            logged_session fs(
                live.members(),
                volume,
                live.devices(),
                logged_session::mode::writable,
                {},
                [] { return 123456789; }
            );
            exercise(live, fs, nullptr, m, sequence);
        }
        else
        {
            auto a = live.rig.open(true, tiny());
            shora_fs fs(*a, volume, mode::mount);
            fs.configure_cache(4096);
            if (cfg.version == 3)
            {
                fs.configure_split_cache(4096);
            }
            if (cfg.buffered)
            {
                fs.enable_staging(
                    std::make_shared<memory_device>(
                        std::make_shared<media_image>("scratch", 64_KiB),
                        std::make_shared<simulation_scheduler>()
                    )
                );
                fs.enable_append_batching(true);
            }
            exercise(live, fs, a.get(), m, sequence);
        }
    }

    void run(const indices& sequence)
    {
        model initial;
        disk base(cfg, initial);
        {
            disk live(base, cfg.seed, true);
            auto m = initial;
            execute(live, m, sequence);
            disk cold(live, cfg.seed, true);
            cold.verify({m});
        }
        ++counts.runs;
        counts.operations += sequence.size();
        if (site.allowed.empty())
        {
            return;
        }
        replay = true;
        trace.str("");
        disk live(base, cfg.seed, true);
        totals completed = counts;
        try
        {
            execute(live, initial, sequence);
            throw std::runtime_error("scheduled cut missed");
        }
        catch (const power_cut_event&)
        {
            counts = completed;
            const auto& scheduler = *live.rig.metadata.scheduler;
            check(scheduler.plan && scheduler.trace.at(scheduler.plan->event) == site.event, "cut event changed");
            trace << " cut +" << site.relative << " " << site.event
                  << " kind=" << static_cast<unsigned>(scheduler.plan->fault) << "\n";
            disk cold(live, cfg.seed, false);
            cold.verify(site.allowed);
            ++counts.cuts;
            if (cfg.raid.parity())
            {
                cold.rig.restart({static_cast<unsigned>(cfg.seed / 4 % 4)});
                cold.verify(site.allowed);
                ++counts.degraded;
            }
        }
    }
};

std::string attempt(config cfg, const indices& sequence, totals& stats, std::string& operations)
{
    trial current{cfg, stats, {}};
    try
    {
        current.run(sequence);
    }
    catch (const std::exception& e)
    {
        operations = current.trace.str();
        return e.what();
    }
    return {};
}

void run(config cfg, indices sequence, totals& stats)
{
    std::string operations;
    const auto failure = attempt(cfg, sequence, stats, operations);
    if (failure.empty())
    {
        return;
    }
    std::cerr << "FAIL seed=" << cfg.seed << " part=" << cfg.part << " steps=" << sequence.size() << " " << failure
              << "\n"
              << std::flush;
    // Delete chunks, then single operations, always requiring the same
    // diagnostic. No randomness or wall-time limit inside the reducer.
    for (auto width = sequence.size(); width; width /= 2)
    {
        for (std::size_t start = 0; start < sequence.size();)
        {
            const auto kept = std::span(sequence);
            indices candidate(kept.begin(), kept.first(start).end());
            const auto rest = kept.subspan(std::min(start + width, kept.size()));
            candidate.insert(candidate.end(), rest.begin(), rest.end());
            totals ignored;
            std::string shorter;
            if (attempt(cfg, candidate, ignored, shorter) == failure)
            {
                sequence = std::move(candidate);
                operations = std::move(shorter);
            }
            else
            {
                start += width;
            }
        }
    }
    std::cerr << "shora_tests --whole " << cfg.seed << " 0 " << cfg.part << " " << sequence.size();
    for (auto i : sequence)
    {
        std::cerr << " " << i;
    }
    std::cerr << "\n" << operations << "\n";
    throw std::runtime_error(failure);
}

indices steps(unsigned count)
{
    indices out(count);
    std::iota(out.begin(), out.end(), 0U);
    return out;
}
} // namespace

void shorafs_whole_tests()
{
    totals stats;
    for (unsigned part = 0; part < (per_request_durability ? 4U : 8U); ++part)
    {
        for (unsigned layout = 0; layout < 4; ++layout)
        {
            run({4700 + part * 4 + layout, part}, steps(60), stats);
        }
    }
    stats.report();
}

void shorafs_whole_run(int argc, char** argv)
{
    auto number = [](const char* text)
    {
        std::string_view value(text);
        unsigned n = 0;
        auto [end, ec] = std::from_chars(text, text + value.size(), n);
        check(ec == std::errc{} && end == text + value.size(), "invalid whole test argument");
        return n;
    };
    check(argc >= 5, "usage: --whole SEED SECONDS PART [STEPS [INDEX...]]");
    auto seed = number(argv[2]);
    const auto seconds = number(argv[3]);
    const auto part = number(argv[4]);
    check(part < (per_request_durability ? 4U : 8U), "bad whole test part");
    auto sequence = steps(argc > 5 ? number(argv[5]) : 400);
    if (argc > 6)
    {
        check(sequence.size() == static_cast<unsigned>(argc - 6), "wrong replay length");
        for (int i = 6; i < argc; ++i)
        {
            sequence[i - 6] = number(argv[i]);
        }
    }
    totals stats;
    const auto stop = clock::now() + std::chrono::seconds(seconds);
    do
    {
        run({seed++, part}, sequence, stats);
    } while (clock::now() < stop);
    stats.report();
}
} // namespace tau::shora::test
