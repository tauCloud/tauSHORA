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
        check(publish || phase == "verify", "unknown fixture phase");
        const std::vector<std::string> paths{"a", "b", "c", "d"};
        const auto members = open_zoned_files(paths, publish);
        const write_log::devices logs{file_device::open("first", publish), file_device::open("second", publish)};
        using mode = logged_session::mode;
        logged_session fs(members, "files", logs, publish ? mode::writable : mode::read_only);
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
            fs.sync();
            fs.unlink("destination");
        }
        else
        {
            const auto dest = fs.lookup("destination");
            check(!f && dest && fs.list().size() == 1, "rename did not replay");
            byte_buffer expected(8192, 19);
            expected[4095] = expected[4096] = 71;
            check(fs.read(dest->ino, 0, 8193) == expected, "wrong replayed contents");
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
