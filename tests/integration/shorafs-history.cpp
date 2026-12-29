// Only for the disposable regular-file fixture in shorafs-version-history.py.
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "../support/harness.hpp"

#include <iostream>

int main(int argc, char** argv)
{
    using namespace tau::shora;
    using test::check;
    using mode = shora_fs::mode;
    try
    {
        check(argc == 2, "expected fixture phase");
        const std::string_view phase(argv[1]);
        const bool seed = phase == "seed";
        const bool future = phase == "future";
        const bool writable = seed || future;
        check(writable || phase == "verify", "unknown fixture phase");
        const std::vector<std::string> names{"disk-0", "disk-1", "disk-2", "disk-3"};
        const auto members = open_zoned_files(names, writable);
        stripe_array array(checkpoint_store::assemble(members.metadata, writable), members.data);
        if (future)
        {
            // As if the wall clock went back by decades after a point.
            shora_fs::history_options options;
            options.period_ns = 1'000'000'000;
            shora_fs fs(array, "files", mode::format, 0, 4, options);
            fs.create("before");
            fs.sample(INT64_MAX);
            fs.create("after");
            fs.sync();
            return 0;
        }
        shora_fs fs(array, "files", seed ? mode::format : mode::check, 0, 4);
        const byte_buffer original(2_MiB, 19);
        if (seed)
        {
            const auto ino = fs.create("source").ino;
            fs.write(ino, 0, original);
            const auto first = fs.sample(10);
            const auto live = fs.keep(0, ino).kept.value();
            fs.write(ino, 1_MiB - 1, byte_buffer{7, 8});
            fs.rename("source", "dest");
            fs.sample(20);
            check(fs.keep(first.id, ino).kept.has_value(), "promote original file");
            fs.unlink("dest");
            fs.release(live.id);
            fs.sync();
        }
        const auto cuts = fs.list_points();
        check(cuts.size() == 2 && fs.list().empty(), "catalogue or live tree");
        const auto keeps = fs.list_keeps();
        check(
            keeps.size() == 1 && keeps.front().point == cuts.front().id && fs.stats().kept_history == original.size()
                && fs.stats().used == original.size(),
            "wrong surviving keep"
        );
        const auto saved = fs.open_keep(keeps.front().id);
        check(
            saved.lookup("/source")->ino == 2 && !saved.lookup("/dest") && saved.read(2, 0, SIZE_MAX) == original,
            "lost kept file"
        );
        const auto first = fs.open_point(cuts.front().id);
        const auto second = fs.open_point(cuts.back().id);
        auto expected = original;
        expected[1_MiB - 1] = 7;
        expected[1_MiB] = 8;
        check(first.lookup("/source")->ino == 2 && first.read(2, 0, SIZE_MAX) == original, "first sample");
        check(second.lookup("/dest")->ino == 2 && second.read(2, 0, SIZE_MAX) == expected, "second sample");
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
