// Only a private regular file is used. Substitute sector geometry and
// file type at the syscall boundary, keeping real direct I/O and locks.
#include <tau/shora/meta/write_log.hpp>
#include "../support/fixtures.hpp"

#include <linux/fs.h>
#include <sys/uio.h>

namespace
{
struct stat backing{};
std::uint32_t unit = 512;
int failure = 0;
int misalignment = 0;

bool match(const struct stat& st)
{
    return st.st_dev == backing.st_dev && st.st_ino == backing.st_ino;
}

int report(int rc, struct stat* st)
{
    if (rc == 0 && match(*st))
    {
        st->st_mode = (st->st_mode & ~S_IFMT) | S_IFBLK;
    }
    return rc;
}
} // namespace

extern "C" int real_stat(int, struct stat*) asm("__real_fstat");
extern "C" int real_path(const char*, struct stat*) asm("__real_lstat");
extern "C" int fake_stat(int, struct stat*) asm("__wrap_fstat");
extern "C" int fake_path(const char*, struct stat*) asm("__wrap_lstat");
extern "C" int geometry(int, unsigned long, void*) asm("__wrap_ioctl");
extern "C" ssize_t real_sync(int, const iovec*, int, off_t, int) asm("__real_pwritev2");
extern "C" ssize_t fake_sync(int, const iovec*, int, off_t, int) asm("__wrap_pwritev2");

int fake_stat(int fd, struct stat* st)
{
    return report(real_stat(fd, st), st);
}

int fake_path(const char* name, struct stat* st)
{
    return report(real_path(name, st), st);
}

int geometry(int fd, unsigned long operation, void* data)
{
    struct stat st{};
    if (real_stat(fd, &st) == 0 && match(st))
    {
        if (operation == BLKALIGNOFF)
        {
            *static_cast<int*>(data) = misalignment;
            return 0;
        }
        if (operation == BLKGETSIZE64)
        {
            *static_cast<std::uint64_t*>(data) = st.st_size;
            return 0;
        }
        if (operation == BLKSSZGET || operation == BLKPBSZGET)
        {
            *static_cast<std::uint32_t*>(data) = unit;
            return 0;
        }
    }
    errno = ENOTTY;
    return -1;
}

ssize_t fake_sync(int fd, const iovec* vec, int count, off_t pos, int flags)
{
    if (failure)
    {
        errno = failure;
        return failure == EIO ? 1 : -1;
    }
    return real_sync(fd, vec, count, pos, flags);
}

int main()
{
    using namespace tau::shora;
    using namespace tau::shora::test;
    namespace wl = write_log;
    constexpr auto length = 32_KiB;
    const temp_directory tmp;
    const auto sparse = (tmp.path / "sparse").string();
    file_device::create(sparse, length);
    rejects([&] { file_device::open_log(sparse, true, true); });
    const auto file = (tmp.path / "file").string();
    file_device::create_allocated_log(file, length);
    rejects([&] { file_device::initialize_block_log(file, length); });
    const auto direct = file_device::open_log(file, true, true);
    check(direct->alignment() > 1 && direct->is_zero(0, length), "allocated direct log");
    for (const auto sector : {512U, 4096U})
    {
        const auto path = (tmp.path / std::to_string(sector)).string();
        {
            std::ofstream out(path);
            out.seekp(length + file_device::data_offset - 1);
            out.put('x');
        }
        check(real_path(path.c_str(), &backing) == 0 && S_ISREG(backing.st_mode), "regular backing");
        rejects([&] { file_device::initialize_block_log(path, length + 4_KiB); });
        rejects([&] { file_device::initialize_block_log(path, length); });
        check(std::ifstream(path).get() == 0, "nonblank refusal leaves labels alone");
        std::fstream(path).seekp(-1, std::ios::end).put(0);
        unit = 8192;
        rejects([&] { file_device::initialize_block_log(path, length); });
        unit = sector;
        misalignment = 512;
        rejects([&] { file_device::initialize_block_log(path, length); });
        misalignment = 0;
        file_device::initialize_block_log(path, length);
        rejects([&] { file_device::initialize_block_log(path, length); });
        rejects([&] { file_device::open(path); });
        wl::devices media{file_device::open_log(path, true)};
        rejects([&] { file_device::open_log(path, false); });
        check(wl::frame_alignment(media) == unit, "use device alignment");
        if (sector == 4096)
        {
            rejects([&] { wl::frame_alignment(media, 512); });
        }
        const wl::binding config{
            .array = {1},
            .filesystem = {2},
            .log_set = {3},
            .epoch = {4},
            .geometry = {5},
            .volume = "files",
            .segments = 2,
            .segment_bytes = 12_KiB,
            .legs = 1,
            .roster = {wl::member{{6}, media.front()->identity()}},
            .alignment = unit
        };
        wl::format(config, media);
        wl::anchor last;
        {
            wl::writer log(config, media);
            const byte_buffer data{42};
            const wl::item item{wl::item_type::metadata, data};
            for (const int code : {0, EOPNOTSUPP})
            {
                failure = code;
                last = log.append(wl::operation::create, {&item, 1});
                check(log.commit() == last, "range sync or rejected operation fallback");
            }
            failure = EIO;
            log.append(wl::operation::create, {&item, 1});
            rejects([&] { log.commit(); });
            failure = 0;
            rejects([&] { media.front()->flush(); });
        }
        media = {};
        media.front() = file_device::open_log(path, false);
        check(wl::inspect(config, media).selected.committed == last, "last durable group after short write");
    }
    std::cout << "PASS " << checks << " assertions\n";
}
