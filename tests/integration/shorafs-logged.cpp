// Test helper for shorafs-logged.py. Run only inside the disposable fixture.
#include <tau/shora/fs/logged_session.hpp>
#include "../support/harness.hpp"

#include <iostream>

int main(int argc, char** argv)
{
    using namespace tau::shora;
    using test::check;
    try
    {
        check(argc == 2, "expected fixture phase");
        const std::string_view phase(argv[1]);
        const bool publish = phase == "publish" || phase == "seed";
        const bool drain = phase == "drain";
        const bool step = phase == "step";
        const bool wrap = phase == "wrap";
        check(publish || drain || step || wrap || phase == "verify" || phase == "reused", "unknown fixture phase");
        const std::vector<std::string> paths{"a", "b", "c", "d"};
        const bool writable = publish || drain || step || wrap;
        const auto members = open_zoned_files(paths, writable);
        const write_log::devices logs{file_device::open("first", writable), file_device::open("second", writable)};
        using mode = logged_session::mode;
        logged_session fs(members, "files", logs, writable ? mode::writable : mode::read_only);
        if (step)
        {
            const auto result = fs.drain_step(1, true);
            check(result.edits == 1 && result.pages == 1 && result.carried == 1, "expected a partial placement");
            check(fs.stats().committed > fs.stats().applied, "released the carried page");
        }
        if (drain)
        {
            const auto result = fs.drain();
            check(result.edits == 1 && result.appends == 1 && result.pages == 1, "wrong drain batch");
        }
        auto f = fs.lookup("source");
        if (publish)
        {
            if (phase == "seed")
            {
                f = fs.create("source");
                fs.write(f->ino, 0, byte_buffer(8192, 19));
            }
            check(f && fs.read(f->ino, 0, 8192) == byte_buffer(8192, 19), "wrong initial file");
            fs.write(f->ino, 4095, byte_buffer(2, 71));
            fs.rename("source", "destination");
            logged_session::attribute_change change{};
            change.mode = 0640;
            change.mtime_ns = 1'700'000'000'123'456'789;
            fs.set_attributes(f->ino, change);
            fs.sync();
            fs.unlink("destination");
        }
        else
        {
            const auto dest = fs.lookup("destination");
            check(!f && dest && fs.list().size() == 1, "rename did not replay");
            check(dest->attrs.mode == 0640 && dest->attrs.mtime_ns == 1'700'000'000'123'456'789, "wrong attributes");
            byte_buffer expected(8192, 19);
            expected[4095] = expected[4096] = 71;
            if (phase == "reused")
            {
                expected[7001] = 193;
            }
            check(fs.read(dest->ino, 0, 8193) == expected, "wrong replayed contents");
            if (wrap)
            {
                for (unsigned i = 0; i < 24; ++i)
                {
                    expected[7001] = static_cast<std::uint8_t>(170 + i);
                    fs.write(dest->ino, 7001, byte_buffer(1, expected[7001]));
                    logged_session::attribute_change change{};
                    change.mtime_ns = dest->attrs.mtime_ns;
                    fs.set_attributes(dest->ino, change);
                    fs.sync();
                    check(fs.drain().pages == 1 && fs.stats().free_frames == 16384, "lost ring credit");
                    check(fs.read(dest->ino, 0, 8192) == expected, "lost wrapped write");
                }
                fs.audit();
            }
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
