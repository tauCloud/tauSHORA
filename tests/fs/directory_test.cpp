#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <map>
#include <random>
#include <set>

namespace tau::shora::test
{
namespace
{
using listing = std::vector<shora_fs::file>;

listing snapshot(const shora_fs& fs, std::uint64_t dir)
{
    const auto self = require_value(fs.stat(dir), errc::corrupt, "missing test directory");
    auto files = fs.list(dir);
    files.insert(files.begin(), {{dir, 0, ".", dir, true}, {self.parent, 0, "..", dir, true}});
    return files;
}

// The old eager listing is an independent oracle. A small getdents
// buffer can consume just a prefix even when more entries were offered.
void verify(const shora_fs& fs, std::uint64_t dir, std::uint64_t handle, const listing& expected)
{
    std::vector<shora_fs::directory_entry> page;
    auto read = [&](std::size_t offset)
    {
        fs.read_directory(dir, handle, offset, page);
        check(!page.empty() && page.size() <= 66 && page.size() <= expected.size() - offset, "bad cursor page");
        for (const auto& entry : page)
        {
            const auto& want = expected.at(offset++);
            check(
                entry.ino == want.ino && entry.directory == want.directory && entry.name == want.name,
                "stale cookie"
            );
        }
        return page.size();
    };
    for (std::size_t off = 0; off < expected.size();)
    {
        off += std::min<std::size_t>(off % 13 + 1, read(off));
    }
    for (auto off : {130U, 129U, 66U, 65U, 2U, 1U, 0U})
    {
        if (off < expected.size())
        {
            read(off);
        }
    }
    fs.read_directory(dir, handle, expected.size(), page);
    check(page.empty(), "end cookie");
    fs.read_directory(dir, handle, UINT64_MAX, page);
    check(page.empty(), "past-end cookie");
}

void exercise(unsigned format)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    auto array = rig.create(8);
    array->create_volume("view", 8);
    shora_fs fs(*array, "view", shora_fs::mode::format, 384, format);
    const auto src = fs.mkdir("src").ino;
    const auto dst = fs.mkdir("dst").ino;
    const auto empty = fs.mkdir("empty", dst).ino;
    const auto historical = snapshot(fs, empty);
    fs.open_directory(empty, 7);
    check(fs.directory_empty(empty), "empty directory");
    for (auto dir : {src, dst})
    {
        for (unsigned i = 0; i < 193; ++i)
        {
            fs.create(std::string(252, 'x') + std::to_string(100 + i), dir);
        }
    }
    const auto a = snapshot(fs, src);
    const auto b = snapshot(fs, dst);
    check(!fs.directory_empty(src), "directory looks empty");
    fs.open_directory(src, 1);
    fs.open_directory(src, 2);
    fs.open_directory(dst, 3);
    rejects([&] { fs.open_directory(src, 1); });
    rejects([&] { fs.open_directory(a[2].ino, 1); });
    std::vector<shora_fs::directory_entry> page;
    rejects([&] { fs.read_directory(dst, 1, 0, page); });
    fs.close_directory(src, 1);
    rejects([&] { fs.read_directory(src, 1, 0, page); });
    verify(fs, src, 2, a);

    // Changing the backing character storage keeps the file alive.
    // Neighbour insertions and all page boundaries follow.
    fs.write(a[66].ino, 0, byte_buffer(4096, 5));
    fs.truncate(a[66].ino, 8);
    fs.create("first", src);
    fs.create("zz", src);
    fs.rename(a[66].name, b[130].name, src, dst);
    fs.create(a[66].name, src);
    const auto c = snapshot(fs, src);
    fs.open_directory(src, 4);
    fs.unlink(a[130].name, src);
    fs.mkdir(a[130].name, src);
    fs.rename(a[2].name, a[65].name, src, src);
    fs.unlink(a[194].name, src);
    fs.rename(a[67].name, "middle", src, dst);
    rejects([&] { fs.rename("zz", "empty", src, dst); });
    verify(fs, src, 2, a);
    verify(fs, dst, 3, b);
    verify(fs, src, 4, c);
    const auto moved = snapshot(fs, src);
    fs.open_directory(src, 5);
    fs.rename("src", "empty", shora_fs::root, dst);
    verify(fs, empty, 7, historical); // replaced directory is gone
    verify(fs, src, 5, moved);        // old ".." is still root
    const auto now = snapshot(fs, src);
    fs.open_directory(src, 6);
    fs.unlink(a[129].name, src);
    fs.rename("first", "new", src, src);
    fs.rmdir(a[130].name, src);
    verify(fs, src, 2, a);
    verify(fs, dst, 3, b);
    verify(fs, src, 4, c);
    verify(fs, src, 5, moved);
    verify(fs, src, 6, now);
    fs.sync();
    auto cut = rig.fork(power_cut_policy::drop_all);
    auto reopened = cut.open(false);
    shora_fs cold(*reopened, "view", shora_fs::mode::check);
    rejects([&] { cold.read_directory(src, 6, 0, page); });
    cold.open_directory(src, 6);
    verify(cold, src, 6, snapshot(fs, src));
    for (auto handle : {2, 4, 5, 6})
    {
        fs.close_directory(src, handle);
    }
    fs.close_directory(dst, 3);
    fs.close_directory(empty, 7);
}

// A bounded reader follows the descending inode chain. Use the ordinary
// checked namespace as the independent oracle and sort only in this test.
listing descending(const shora_fs& fs, std::uint64_t ino)
{
    auto rows = snapshot(fs, ino);
    std::ranges::sort(std::span(rows).subspan(2), std::greater<>(), &shora_fs::file::ino);
    return rows;
}

void bounded_handles()
{
    using mode = shora_fs::mode;
    constexpr auto index = "fs/view";
    v9_rig rig({raid_layout::mirror, 2}, 10, 128_MiB, {4096, 512, 512, 0, 0});
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t nested = 0;
    std::uint64_t payload = 0;
    const byte_buffer data(128_KiB, 0x62);
    {
        auto array = rig.create(8);
        array->create_volume("view", 8);
        shora_fs fs(*array, "view", mode::format, 512, 3);
        a = fs.mkdir("one").ino;
        b = fs.mkdir("two").ino;
        nested = fs.mkdir("nested", b).ino;
        for (unsigned i = 0; i < 192; ++i)
        {
            auto name = std::string(252, 'k') + std::to_string(i + 100);
            fs.create(name, a);
            fs.create(name, b);
        }
        fs.unlink(std::string(252, 'k') + "142", a);
        payload = fs.create("data", a).ino;
        fs.write(payload, 4096, data);
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    auto array = rig.open(false);
    listing root;
    listing first;
    listing second;
    listing empty;
    shora_fs::statistics usage;
    {
        shora_fs checked(*array, "view", mode::check);
        root = descending(checked, shora_fs::root);
        first = descending(checked, a);
        second = descending(checked, b);
        empty = descending(checked, nested);
        usage = checked.stats();
    }
    const auto before = rig.metadata.scheduler->events;
    {
        shora_fs fs(*array, "view", mode::bounded_check);
        const auto live = fs.stats();
        check(
            !fs.writable() && fs.entry_count() == 387 && fs.format_version() == 3 && live.live == data.size()
                && live.live == usage.live && live.reserve == usage.reserve && live.capacity == usage.capacity
                && live.written == usage.written,
            "bounded mount statfs"
        );
        check(
            !fs.cache_stats().capacity_bytes && !fs.staging_stats().capacity && !fs.maintain() && !fs.writeback_step()
                && !fs.prepare_read_hint(payload, 4096, 4096),
            "bounded mount must stay cold"
        );
        check(
            fs.directory_empty(nested) && !fs.directory_empty(a) && !fs.directory_empty(shora_fs::root),
            "bounded emptiness"
        );
        const auto saved = require_value(fs.lookup("data", a), errc::corrupt, "missing test file");
        check(
            saved.ino == payload && saved.allocated == data.size() && saved.attrs == first.at(2).attrs
                && fs.extent_count(payload) == 1 && !fs.lookup("data", b),
            "bounded metadata"
        );
        check(
            fs.read(payload, 4096, data.size() + 1) == data && fs.read(payload, 4095, 2) == byte_buffer{0, 0x62},
            "bounded read"
        );
        fs.touch_access(a);
        fs.touch_access(payload);
        check(
            fs.stat(payload).value().attrs == saved.attrs && fs.stat(a).value().attrs == root.back().attrs,
            "read-only calls changed atime"
        );
        fs.configure_cache(0);
        fs.configure_split_cache(0);
        fs.clear_cache();
        rejects([&] { fs.configure_cache(4_KiB); });
        rejects([&] { fs.configure_split_cache(4_KiB); });
        rejects([&] { fs.cache_file(payload, shora_fs::selection::drop); });
        rejects([&] { fs.list(a); });
        rejects([&] { fs.sync(); });
        rejects([&] { fs.collect(); });
        rejects([&] { fs.grow_metadata(1024); });
        rejects([&] { fs.enable_append_batching(); });
        rejects([&] { fs.enable_staging({}); });
        rejects([&] { fs.write(payload, 0, data); });
        rejects([&] { fs.truncate(payload, 0); });
        rejects([&] { fs.set_attributes(payload, {}); });
        rejects([&] { fs.open_directory(payload, 0); });
        fs.open_directory(shora_fs::root, 1);
        fs.open_directory(a, 1);
        fs.open_directory(a, 2);
        fs.open_directory(b, 1);
        fs.open_directory(nested, 1);
        rejects([&] { fs.open_directory(a, 1); });
        rejects([&] { fs.unlink("data", a); });
        rejects([&] { fs.rename("data", "gone", a, b); });
        std::vector<shora_fs::directory_entry> page;
        fs.read_directory(a, 1, 0, page);
        check(page.size() == 66 && page.at(2).ino == payload, "first bounded page");
        const auto warm = array->index_stats(index);
        for (unsigned i = 1; i < 66; ++i)
        {
            fs.read_directory(a, 1, i, page);
            check(page.size() == 66 - i && page.front().ino == first.at(i).ino, "short reply advances within page");
        }
        const auto after = array->index_stats(index);
        check(warm.reads == after.reads && warm.hits == after.hits, "short replies must not restart scanning");
        // Evict a partially consumed page. Resume from saved slots after
        // a different handle has scanned a later page or another parent.
        for (unsigned i : {2U, 66U, 130U, 65U, 0U, 197U, 1U, 192U})
        {
            fs.read_directory(a, 2, i, page);
            fs.read_directory(b, 1, i, page);
            fs.read_directory(a, 1, 65, page);
            check(page.size() == 1 && page.front().ino == first.at(65).ino, "interleaved bounded readers");
        }
        verify(fs, shora_fs::root, 1, root);
        verify(fs, nested, 1, empty);
        verify(fs, b, 1, second);
        verify(fs, a, 2, first);
        fs.close_directory(a, 2);
        rejects([&] { fs.read_directory(a, 2, 0, page); });
        fs.open_directory(a, 2);
        verify(fs, a, 2, first);
        // A leaf failure while filling a later page must never commit
        // a partially advanced cursor. Repair the simulated page and retry.
        paged_index::index_payload part{};
        bool found = false;
        for (std::uint64_t key = 0; key < array->index_stats(index).entries; key += 2)
        {
            part = array->index_get(index, key).value();
            decoder d{part};
            if (d.u8() == 1 && d.u64() == first.at(106).ino)
            {
                found = true;
                break;
            }
        }
        check(found, "missing directory fault target");
        auto flip = [&]
        {
            for (auto& disk : rig.metadata.media)
            {
                bool touched = false;
                for (auto& [key, bytes] : disk->pages)
                {
                    if (!std::ranges::search(*bytes, std::string_view("tauSHORA-index-page")).empty()
                        && !std::ranges::search(*bytes, part).empty())
                    {
                        disk->corrupt((key + 1) * v9_media::page_size - 1);
                        touched = true;
                    }
                }
                check(touched, "missing directory leaf");
            }
            array->set_index_cache_pages(index, 1);
            check(array->index_get(index, 0).has_value(), "evict metadata leaf");
            array->set_index_cache_pages(index, 64);
        };
        fs.read_directory(a, 1, 0, page);
        flip();
        rejects([&] { fs.read_directory(a, 1, 66, page); });
        flip();
        fs.read_directory(a, 1, 66, page);
        check(page.size() == 64 && page.front().ino == first.at(66).ino, "retry after metadata failure");
        verify(fs, a, 1, first);
        // Leave open handles during destruction to exercise unmount.
    }
    shora_fs reopened(*array, "view", mode::bounded_check);
    std::vector<shora_fs::directory_entry> page;
    rejects([&] { reopened.read_directory(a, 1, 0, page); });
    check(
        reopened.read(payload, 4096, data.size()) == data && before == rig.metadata.scheduler->events,
        "read-only unmount wrote data or leaked a lease"
    );
}

array_options tiny_index(const std::string& id)
{
    array_options options;
    options.index_cache_id = id;
    options.index_cache_pages = 2;
    return options;
}

// Sixteen short records per leaf. Even when the cache cannot hold
// the radix path, a contiguous chain needs only one descent per leaf.
void streaming_mount(unsigned format)
{
    constexpr auto index = "fs/pages";
    constexpr unsigned count = 320;
    v9_rig rig({raid_layout::mirror, 2}, 10, 128_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = rig.create(6);
        array->create_volume("pages", 6);
        shora_fs fs(*array, "pages", shora_fs::mode::format, 384, format);
        for (unsigned i = 0; i < count; ++i)
        {
            fs.create(std::to_string(i));
        }
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    constexpr auto last = 4 * (count - 1);
    auto options = tiny_index(index);
    std::function<void()> evict;
    options.test_hook = [&](std::string_view site, std::uint64_t key)
    {
        if (evict && site == "index.scan_pair" && key == last + 2)
        {
            evict();
        }
        return false;
    };
    auto array = rig.open(true, options);
    const auto before = array->index_stats(index);
    {
        shora_fs fs(*array, "pages", shora_fs::mode::mount);
        const auto after = array->index_stats(index);
        const auto reads = after.reads - before.reads;
        constexpr std::uint64_t leaves = count / 16;
        check(fs.entry_count() == count && after.cached_pages == 2 && after.height >= 2, "tiny mount cache");
        check(reads >= leaves - 1 && reads <= leaves * (after.height + 1U), "repeated inode leaf descent");
    }

    // Corrupt both copies after reading the inode but before its
    // attributes. Force eviction. A weak shortcut must miss and fail.
    const auto part = array->index_get(index, last).value();
    const auto flip = [&]
    {
        for (auto& member : rig.metadata.media)
        {
            bool found = false;
            for (const auto& [id, bytes] : member->pages)
            {
                if (!std::ranges::search(*bytes, std::string_view("tauSHORA-index-page")).empty()
                    && !std::ranges::search(*bytes, part).empty())
                {
                    member->corrupt((id + 1) * v9_media::page_size - 1);
                    found = true;
                }
            }
            check(found, "missing inode page");
        }
    };
    bool damaged = false;
    evict = [&]
    {
        flip();
        damaged = true;
        check(array->index_get(index, 0).has_value(), "evict inode page");
    };
    rejects([&] { shora_fs fs(*array, "pages", shora_fs::mode::mount); });
    check(damaged, "missed eviction during inode decode");
    evict = {};
    rejects([&] { shora_fs fs(*array, "pages", shora_fs::mode::check); });
    flip();
    shora_fs recovered(*array, "pages", shora_fs::mode::check);
    check(recovered.lookup(std::to_string(count - 1)).value().ino == count + 1, "bad retry after leaf damage");
}

// Compare repeated splits, cross-page replacements and coalescing to
// an independent ordered namespace. Keep handles to earlier generations
// open throughout, including after every one of their children is gone.
void name_pages(unsigned format)
{
    using entry = std::pair<std::uint64_t, std::string>;
    std::map<entry, std::uint64_t> expected;
    std::array<std::uint64_t, 3> dirs{};
    auto compare = [&](const shora_fs& fs)
    {
        check(fs.entry_count() == expected.size() + dirs.size(), "namespace count");
        auto want = expected.begin();
        for (auto dir : dirs)
        {
            const auto children = fs.list(dir);
            check(fs.directory_empty(dir) == children.empty(), "empty lookup across parents");
            for (const auto& f : children)
            {
                check(
                    want != expected.end() && want->first == entry{dir, f.name} && want->second == f.ino,
                    "ordered page mismatch"
                );
                const auto found = fs.lookup(f.name, dir);
                check(found && found->ino == f.ino && found->parent == dir, "wrong child");
                ++want;
            }
        }
        check(want == expected.end(), "lost name");
    };
    const auto options = tiny_index("fs/pages");
    v9_rig rig({raid_layout::mirror, 2}, 10, 128_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = rig.create(6, 64_KiB, options);
        array->create_volume("pages", 6);
        shora_fs fs(*array, "pages", shora_fs::mode::format, 1024, format);
        std::mt19937 random(47011); // NOLINT(bugprone-random-generator-seed) Replayable name trace.
        auto name = [](unsigned n)
        { return std::string(n % 5 == 0 ? 250 : 1, n % 2 ? 'a' : '\xff') + std::to_string(10000 + n); };
        auto add = [&](std::uint64_t parent, const std::string& label)
        {
            check(!fs.lookup(label, parent), "unexpected existing key");
            const auto ino = fs.create(label, parent).ino;
            check(expected.emplace(entry{parent, label}, ino).second, "duplicate model key");
        };
        std::array<listing, 3> old;
        for (unsigned i = 0; i < dirs.size(); ++i)
        {
            const auto dir = dirs[i] = fs.mkdir(std::to_string(i)).ino;
            for (unsigned j = 0; j < 257; ++j)
            {
                add(dir, name(j));
            }
            old[i] = snapshot(fs, dir);
            fs.open_directory(dir, 1);
        }
        const auto cut = format == 4 ? fs.sample(1).id : 0;
        auto pick = [&] { return std::next(expected.begin(), random() % expected.size()); };
        for (unsigned step = 0; step < 1500; ++step)
        {
            if (step % 4 == 0)
            {
                add(dirs[random() % dirs.size()], name(1000 + step));
            }
            else
            {
                auto src = pick();
                auto dest = step % 4 == 1 ? pick()->first : entry{dirs[random() % dirs.size()], name(1000 + step)};
                fs.rename(src->first.second, dest.second, src->first.first, dest.first);
                const auto ino = src->second;
                expected.erase(src);
                expected[dest] = ino;
            }
            if (step % 100 == 0)
            {
                compare(fs);
                fs.sync();
                array->checkpoint();
                auto image = rig.fork(power_cut_policy::drop_all);
                auto cold = image.open(false, options);
                const auto before = cold->index_stats("fs/pages");
                shora_fs checked(*cold, "pages", shora_fs::mode::check);
                const auto after = cold->index_stats("fs/pages");
                check(after.cached_pages <= 2, "random model exceeded cache limit");
                if (format == 3)
                {
                    const auto reads = after.reads - before.reads;
                    check(reads >= after.used_pages && reads <= 2ULL * after.used_pages, "repeated cold index scan");
                    // The scan is gone. Exercise eviction again on the
                    // same tree, with the original two-page limit.
                    for (std::uint64_t key = 0; key < after.entries; key += 64)
                    {
                        check(cold->index_get_pair("fs/pages", key).has_value(), "missing slot after scan");
                    }
                }
                const auto start = format == 3 ? after.reads : before.reads;
                check(cold->index_stats("fs/pages").reads > start + 100, "random model missed eviction");
                compare(checked);
                if (cut)
                {
                    const auto dir = step / 100 % dirs.size();
                    const auto children = checked.open_point(cut).list(dirs[dir]);
                    check(children.size() + 2 == old[dir].size(), "historical listing size");
                    for (std::size_t j = 0; j < children.size(); ++j)
                    {
                        const auto& want = old[dir][j + 2];
                        check(children[j].ino == want.ino && children[j].name == want.name, "historical child");
                    }
                }
            }
        }
        while (!expected.empty())
        {
            auto it = pick();
            fs.unlink(it->first.second, it->first.first);
            expected.erase(it);
            if (expected.size() % 127 == 0)
            {
                compare(fs);
            }
        }
        for (unsigned i = 0; i < dirs.size(); ++i)
        {
            verify(fs, dirs[i], 1, old[i]);
            fs.close_directory(dirs[i], 1);
        }
        for (unsigned j = 0; j < 512; ++j)
        {
            add(dirs[2], name(511 - j));
        }
        compare(fs);
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    auto reopened = rig.open(false, options);
    shora_fs cold(*reopened, "pages", shora_fs::mode::check);
    compare(cold);
}

void interrupted_rename(unsigned format, bool checkpoint)
{
    v9_rig source({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = source.create(8);
        array->create_volume("view", 8);
        shora_fs fs(*array, "view", shora_fs::mode::format, 384, format);
        for (unsigned i = 0; i < 128; ++i)
        {
            fs.create("entry-" + std::to_string(i));
        }
        if (format == 4)
        {
            fs.sample(1);
        }
        fs.sync();
        array->checkpoint();
    }
    const auto options = tiny_index("fs/view");
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::io_error})
    {
        for (std::size_t at = 0;; ++at)
        {
            auto live = source.fork(power_cut_policy::drop_all);
            auto array = live.open(true, options);
            shora_fs fs(*array, "view", shora_fs::mode::mount);
            const auto old = snapshot(fs, shora_fs::root);
            fs.open_directory(shora_fs::root, 1);
            auto& scheduler = *live.metadata.scheduler;
            scheduler.plan = fault_plan{scheduler.events + at, fault, 32};
            bool interrupted = false;
            try
            {
                fs.rename(old[2].name, old[66].name);
                if (checkpoint)
                {
                    array->checkpoint();
                }
                else
                {
                    fs.sync();
                }
            }
            catch (const power_cut_event&)
            {
                interrupted = true;
            }
            catch (const error& e)
            {
                if (fault != fault_kind::io_error || e.code != errc::io)
                {
                    throw;
                }
                interrupted = true;
            }
            auto cut = live.fork(power_cut_policy::drop_all);
            auto opened = cut.open(false, options);
            shora_fs cold(*opened, "view", shora_fs::mode::check);
            cold.open_directory(shora_fs::root, 1);
            auto expected = old;
            if (!cold.lookup(old[2].name))
            {
                expected[66].ino = old[2].ino;
                expected.erase(expected.begin() + 2);
            }
            verify(cold, shora_fs::root, 1, expected);
            if (format == 4)
            {
                auto point = cold.open_point(cold.list_points().at(0).id);
                check(
                    point.lookup("/" + old[2].name).value().ino == old[2].ino
                        && point.lookup("/" + old[66].name).value().ino == old[66].ino,
                    "rename changed sampled names"
                );
            }
            if (!interrupted)
            {
                check(at && expected.size() + 1 == old.size(), "missing namespace checkpoint");
                break;
            }
        }
    }
}

byte_buffer contents(std::size_t size, std::uint32_t seed)
{
    std::mt19937 random(seed);
    byte_buffer out(size);
    std::ranges::generate(out, [&] { return static_cast<std::uint8_t>(random()); });
    return out;
}

// Removed and replaced files stay usable by inode number, survive GC and a
// remount without a name, and give their space back exactly once.
void unlinked_files()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    const std::string long_name(255, 'v');
    const auto first = contents(48_KiB, 11);
    const auto second = contents(20_KiB, 12);
    const auto update = contents(8_KiB, 13);
    std::uint64_t dir{};
    std::uint64_t removed{};
    std::uint64_t replaced{};
    std::uint64_t winner{};
    std::uint64_t live{};
    auto same = [](const shora_fs& fs, std::uint64_t ino, const byte_buffer& expected)
    { check(fs.read(ino, 0, expected.size()) == expected, "unlinked file contents changed"); };
    auto edited = first;
    std::ranges::copy(update, edited.begin() + 4096);
    {
        auto array = rig.create(8);
        array->create_volume("view", 8);
        shora_fs fs(*array, "view", shora_fs::mode::format, 384, 3);
        dir = fs.mkdir("dir").ino;
        winner = fs.create("new", dir).ino;
        fs.write(winner, 0, second);
        live = fs.stats().live;
        removed = fs.create(long_name, dir).ino;
        replaced = fs.create("target").ino;
        fs.write(removed, 0, first);
        fs.write(replaced, 0, first);
        fs.open_directory(dir, 1);
        const auto before = snapshot(fs, dir);

        fs.unlink(long_name, dir, true);
        fs.rename("new", "target", dir, shora_fs::root, true);
        verify(fs, dir, 1, before);
        check(!fs.lookup(long_name, dir) && fs.lookup("target")->ino == winner, "name did not switch");
        check(fs.directory_empty(dir) && fs.list().size() == 2, "unlinked file is still listed");
        check(fs.orphans() == std::vector{removed, replaced}, "missing unlinked files");
        same(fs, removed, first);
        fs.write(replaced, 4096, update);
        same(fs, replaced, edited);
        same(fs, winner, second);
        rejects([&] { fs.reclaim(winner); });
        rejects([&] { fs.unlink("dir", shora_fs::root, true); });
        rejects([&] { (void)fs.lookup("2", shora_fs::unlinked); });
        rejects([&] { fs.create("x", shora_fs::unlinked); });
        rejects([&] { fs.rename("target", "x", shora_fs::root, shora_fs::unlinked); });
        // The old name is free at once and leads to another inode.
        const auto again = fs.create(long_name, dir).ino;
        check(again != removed, "inode number reused");
        fs.unlink(long_name, dir);
        fs.close_directory(dir, 1);
        fs.rmdir("dir");
        while (fs.collect())
        {
        }
        same(fs, removed, first);
        same(fs, replaced, edited);
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    {
        auto array = rig.open(false);
        for (auto access : {shora_fs::mode::check, shora_fs::mode::bounded_check})
        {
            shora_fs cold(*array, "view", access);
            auto found = cold.orphans();
            std::ranges::sort(found);
            check(found == std::vector{removed, replaced}, "unlinked files lost on remount");
            check(!cold.lookup(long_name) && cold.lookup("target")->ino == winner, "recovered names");
            same(cold, removed, first);
            same(cold, replaced, edited);
        }
    }
    rig.restart();
    {
        auto array = rig.open();
        shora_fs fs(*array, "view", shora_fs::mode::mount);
        for (auto ino : fs.orphans())
        {
            fs.reclaim(ino);
            check(!fs.stat(ino), "reclaimed file remains");
            rejects([&] { fs.reclaim(ino); });
        }
        check(fs.orphans().empty() && fs.stats().live == live, "space was not reclaimed");
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    auto array = rig.open(false);
    shora_fs cold(*array, "view", shora_fs::mode::check);
    check(cold.orphans().empty() && cold.stats().live == live, "reclaimed space returned");
    same(cold, winner, second);

    v9_rig old({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    auto legacy = old.create(8);
    legacy->create_volume("view", 8);
    shora_fs fs(*legacy, "view", shora_fs::mode::format, 384, 2);
    fs.create("a");
    fs.create("b");
    rejects([&] { fs.unlink("a", shora_fs::root, true); });
    rejects([&] { fs.rename("a", "b", shora_fs::root, shora_fs::root, true); });
    check(fs.list().size() == 2, "rejected removal changed format 2");
}

// Remove runs at the head, middle and tail. A cut must not publish a
// partial chain or free a slot that is still reachable.
void interrupted_reclaim()
{
    v9_rig source({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    std::vector<std::uint64_t> victims;
    std::vector<std::uint64_t> kept;
    const auto bytes = contents(16_KiB, 42);
    {
        auto array = source.create(8);
        array->create_volume("view", 8);
        shora_fs fs(*array, "view", shora_fs::mode::format, 384, 3);
        for (unsigned i = 0; i < 8; ++i)
        {
            const auto name = std::to_string(i);
            const auto ino = fs.create(name).ino;
            fs.write(ino, 0, bytes);
            if (i == 2 || i == 5)
            {
                kept.push_back(ino);
            }
            else
            {
                fs.unlink(name, shora_fs::root, true);
                victims.push_back(ino);
            }
        }
        rejects([&] { fs.reclaim_batch(std::array{victims[0], victims[0]}); });
        rejects([&] { fs.reclaim_batch(std::array{victims[1], victims[0]}); });
        rejects([&] { fs.reclaim_batch(std::array{victims[0], kept[0]}); });
        fs.sync();
        array->checkpoint();
    }
    bool retained = false;
    for (std::uint64_t at = 0;; ++at)
    {
        auto live = source.fork(power_cut_policy::drop_all);
        auto array = live.open();
        shora_fs fs(*array, "view", shora_fs::mode::mount);
        auto& scheduler = *live.metadata.scheduler;
        scheduler.plan = fault_plan{scheduler.events + at, fault_kind::crash_before, 32};
        bool interrupted = false;
        try
        {
            fs.reclaim_batch(victims);
            fs.sync();
        }
        catch (const power_cut_event&)
        {
            interrupted = true;
        }
        auto cut = live.fork(power_cut_policy::drop_all);
        auto opened = cut.open(false);
        check(shora_fs::fsck(*opened, "view").clean(), "reclaim chain");
        shora_fs cold(*opened, "view", shora_fs::mode::check);
        auto left = cold.orphans();
        std::ranges::sort(left);
        check(left.empty() || left == victims, "partial reclaim batch");
        check(cold.stats().live == (left.size() + kept.size()) * bytes.size(), "reclaim accounting");
        for (const auto ino : kept)
        {
            check(cold.read(ino, 0, bytes.size()) == bytes, "reclaimed a live neighbour");
        }
        if (!interrupted)
        {
            check(retained && left.empty(), "reclaim cut coverage");
            break;
        }
        retained = retained || !left.empty();
    }
}

// Every cut leaves either both old names or the new name plus one
// unlinked file. The replaced contents are never lost or exposed.
void interrupted_replacement()
{
    v9_rig source({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    const auto old = contents(16_KiB, 21);
    const auto fresh = contents(12_KiB, 22);
    std::uint64_t victim{};
    std::uint64_t winner{};
    {
        auto array = source.create(8);
        array->create_volume("view", 8);
        shora_fs fs(*array, "view", shora_fs::mode::format, 384, 3);
        victim = fs.create("ref").ino;
        winner = fs.create("ref.lock").ino;
        fs.write(victim, 0, old);
        fs.write(winner, 0, fresh);
        fs.sync();
        array->checkpoint();
    }
    unsigned before = 0;
    unsigned after = 0;
    for (std::uint64_t at = 0;; ++at)
    {
        auto live = source.fork(power_cut_policy::drop_all);
        auto array = live.open();
        shora_fs fs(*array, "view", shora_fs::mode::mount);
        auto& scheduler = *live.metadata.scheduler;
        scheduler.plan = fault_plan{scheduler.events + at, fault_kind::crash_before, 32};
        bool interrupted = false;
        try
        {
            fs.rename("ref.lock", "ref", shora_fs::root, shora_fs::root, true);
            fs.sync();
            fs.reclaim(victim);
            fs.sync();
        }
        catch (const power_cut_event&)
        {
            interrupted = true;
        }
        if (!interrupted)
        {
            break;
        }
        auto cut = live.fork(power_cut_policy::drop_all);
        auto opened = cut.open(false);
        shora_fs cold(*opened, "view", shora_fs::mode::check);
        const bool switched = !cold.lookup("ref.lock");
        ++(switched ? after : before);
        const auto name = cold.lookup("ref");
        check(name && name->ino == (switched ? winner : victim), "replacement was not atomic");
        check(cold.read(winner, 0, fresh.size()) == fresh, "new contents lost");
        if (cold.stat(victim))
        {
            check(cold.read(victim, 0, old.size()) == old, "old contents lost");
        }
        check(cold.orphans().size() == (switched && cold.stat(victim) ? 1U : 0U), "unlinked file accounting");
    }
    check(before && after, "cuts must cover both sides of the replacement");
}

// Compare names, contents, unlinked files and space with a plain model
// across random edits, listings, GC and remounts.
void random_model(unsigned seed, bool buffered)
{
    std::mt19937 random(seed);
    auto roll = [&](unsigned n) { return static_cast<unsigned>(random() % n); };
    v9_rig rig({raid_layout::raid10, 4}, 24, 128_MiB, {4096, 512, 512, 0, 0});
    using place = std::pair<std::uint64_t, std::string>;
    std::map<place, std::uint64_t> names;
    std::map<std::uint64_t, byte_buffer> data;
    std::set<std::uint64_t> orphans;
    std::vector<std::uint64_t> dirs{shora_fs::root};
    auto name = [&]
    {
        const auto i = roll(40);
        return std::string(i % 4 == 0 ? 250 : i % 4 == 1 ? 60 : 0, 'n') + std::to_string(i);
    };
    std::uint64_t handle = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, listing> open;
    auto compare = [&](const shora_fs& fs)
    {
        auto found = fs.orphans();
        std::ranges::sort(found);
        check(std::ranges::equal(found, orphans), "model orphans");
        for (const auto& [where, ino] : names)
        {
            const auto f = fs.lookup(where.second, where.first);
            check(f && f->ino == ino && f->size == data.at(ino).size(), "model name");
        }
        for (const auto& [ino, bytes] : data)
        {
            const auto f = fs.stat(ino);
            check(f && (f->parent == shora_fs::unlinked) == orphans.contains(ino), "model inode");
            check(fs.read(ino, 0, bytes.size() + 1) == bytes, "model contents");
        }
    };
    for (unsigned round = 0; round < 5; ++round)
    {
        {
            auto array = round ? rig.open() : rig.create(20);
            if (!round)
            {
                array->create_volume("view", 20);
            }
            shora_fs fs(
                *array,
                "view",
                round ? shora_fs::mode::mount : shora_fs::mode::format,
                round ? 0 : 384,
                round ? 2 : 3
            );
            if (!round)
            {
                dirs.push_back(fs.mkdir("d1").ino);
                dirs.push_back(fs.mkdir("d2", dirs.back()).ino);
            }
            auto media = std::make_shared<media_image>("scratch", 4_MiB);
            if (buffered)
            {
                fs.enable_staging(std::make_shared<memory_device>(media, std::make_shared<simulation_scheduler>()));
                fs.enable_append_batching(true);
            }
            open.clear();
            for (unsigned i = 0; i < 400; ++i)
            {
                const auto dir = dirs[roll(dirs.size())];
                const auto what = name();
                const auto it = names.find({dir, what});
                const auto op = roll(100);
                if (op < 30)
                {
                    if (it == names.end())
                    {
                        const auto ino = fs.create(what, dir).ino;
                        names[{dir, what}] = ino;
                        data[ino] = {};
                    }
                }
                else if (op < 55 && !data.empty())
                {
                    auto d = std::next(data.begin(), roll(data.size()));
                    auto& old = d->second;
                    const bool big = roll(4) == 0;
                    const auto offset = big ? old.size() / 4096 * 4096 : roll(old.size() + 1);
                    if (offset < 1_MiB)
                    {
                        const auto bytes = contents(big ? 128_KiB : 1 + roll(12000), random());
                        fs.write(d->first, offset, bytes);
                        old.resize(std::max<std::size_t>(old.size(), offset + bytes.size()));
                        std::ranges::copy(bytes, old.begin() + offset);
                    }
                }
                else if (op < 68)
                {
                    if (it != names.end())
                    {
                        const bool keep = roll(3);
                        const auto ino = it->second;
                        fs.unlink(what, dir, keep);
                        names.erase(it);
                        keep ? void(orphans.insert(ino)) : void(data.erase(ino));
                    }
                }
                else if (op < 85 && !names.empty())
                {
                    const auto from = std::next(names.begin(), roll(names.size()));
                    const auto ino = from->second;
                    const bool keep = roll(3);
                    const auto key = from->first;
                    fs.rename(key.second, what, key.first, dir, keep);
                    if (key != place{dir, what})
                    {
                        if (it != names.end())
                        {
                            const auto victim = it->second;
                            keep ? void(orphans.insert(victim)) : void(data.erase(victim));
                        }
                        names.erase(key);
                        names[{dir, what}] = ino;
                    }
                }
                else if (op < 93 && !orphans.empty())
                {
                    const auto ino = *std::next(orphans.begin(), roll(orphans.size()));
                    fs.reclaim(ino);
                    orphans.erase(ino);
                    data.erase(ino);
                }
                else if (op < 95)
                {
                    fs.open_directory(dir, ++handle);
                    open[{dir, handle}] = snapshot(fs, dir);
                }
                else if (op < 97 && !open.empty())
                {
                    const auto o = std::next(open.begin(), roll(open.size()));
                    fs.close_directory(o->first.first, o->first.second);
                    open.erase(o);
                }
                else if (op < 98)
                {
                    fs.sync();
                }
                else if (op < 99)
                {
                    fs.collect();
                }
                if (i % 40 == 0)
                {
                    compare(fs);
                    for (const auto& [h, want] : open)
                    {
                        verify(fs, h.first, h.second, want);
                    }
                }
            }
            compare(fs);
            fs.sync();
            array->checkpoint();
        }
        rig.restart();
        {
            auto array = rig.open(false);
            check(shora_fs::fsck(*array, "view").clean(), "model fsck");
            for (auto access : {shora_fs::mode::check, shora_fs::mode::bounded_check})
            {
                shora_fs cold(*array, "view", access);
                compare(cold);
                std::uint64_t live = 0;
                for (const auto& d : data)
                {
                    live += cold.stat(d.first)->allocated;
                }
                check(cold.stats().live == live, "model live bytes");
            }
        }
        rig.restart();
    }
}
} // namespace

void shorafs_directory_tests()
{
    for (unsigned seed = 1; seed <= 6; ++seed)
    {
        random_model(seed, seed % 2 && !per_request_durability);
    }
    unlinked_files();
    interrupted_reclaim();
    interrupted_replacement();
    exercise(2);
    exercise(3);
    name_pages(2);
    bounded_handles();
    for (unsigned format : {3U, 4U})
    {
        streaming_mount(format);
        name_pages(format);
        interrupted_rename(format, false);
        interrupted_rename(format, true);
    }
}
} // namespace tau::shora::test
