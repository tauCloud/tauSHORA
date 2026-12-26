#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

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

    // Changing the backing character storage keeps the file and ordered
    // set node alive. Neighbour insertions and all page boundaries follow.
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

void interrupted_rename()
{
    v9_rig source({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = source.create(8);
        array->create_volume("view", 8);
        shora_fs fs(*array, "view", shora_fs::mode::format, 384, 3);
        for (unsigned i = 0; i < 128; ++i)
        {
            fs.create("entry-" + std::to_string(i));
        }
        fs.sync();
        array->checkpoint();
    }
    for (auto fault : {fault_kind::crash_before, fault_kind::torn, fault_kind::io_error})
    {
        auto live = source.fork(power_cut_policy::drop_all);
        auto array = live.open();
        shora_fs fs(*array, "view", shora_fs::mode::mount);
        const auto old = snapshot(fs, shora_fs::root);
        fs.open_directory(shora_fs::root, 1);
        auto& scheduler = *live.metadata.scheduler;
        scheduler.plan = fault_plan{scheduler.events, fault, 32};
        bool interrupted = false;
        try
        {
            fs.rename(old[2].name, old[66].name);
            fs.sync();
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
        check(interrupted, "missing namespace fault");
        auto cut = live.fork(power_cut_policy::drop_all);
        auto opened = cut.open(false);
        shora_fs cold(*opened, "view", shora_fs::mode::check);
        cold.open_directory(shora_fs::root, 1);
        auto expected = old;
        if (!cold.lookup(old[2].name))
        {
            expected[66].ino = old[2].ino;
            expected.erase(expected.begin() + 2);
        }
        verify(cold, shora_fs::root, 1, expected);
    }
}
} // namespace

void shorafs_directory_tests()
{
    exercise(2);
    exercise(3);
    interrupted_rename();
}
} // namespace tau::shora::test
