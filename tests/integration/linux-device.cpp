// Invoked only by linux-zoned.py on newly created, memory-backed null_blk devices.
#include <tau/shora/device/linux_zoned.hpp>

#include <cstdarg>
#include <filesystem>
#include <fstream>
#include <iostream>

#include <fcntl.h>
#include <linux/blkzoned.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
using namespace tau::shora;
#ifdef TAUSHORA_TEST_REPORT_BUDGET
// The adapter passes a pointer as the third argument of each ioctl.
static unsigned batch_reports, single_reports;
extern "C" int __real_ioctl(int, unsigned long, ...);

extern "C" int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    auto* argument = va_arg(args, void*);
    va_end(args);
    if (request == BLKREPORTZONE && static_cast<blk_zone_report*>(argument)->nr_zones > 1)
    {
        ++batch_reports;
    }
    if (request == BLKREPORTZONE && static_cast<blk_zone_report*>(argument)->nr_zones == 1)
    {
        ++single_reports;
    }
    return __real_ioctl(fd, request, argument);
}
#endif
namespace
{
unsigned checks = 0;

void check(bool ok, const char* message)
{
    ++checks;
    require(ok, errc::invalid, message);
}

template <class F>
void rejects(F f)
{
    bool rejected = false;
    try
    {
        f();
    }
    catch (const error&)
    {
        rejected = true;
    }
    check(rejected, "expected rejection");
}

std::string read_text(const std::filesystem::path& p)
{
    std::ifstream in(p);
    std::string s;
    std::getline(in, s);
    return s;
}

void raw_write(const std::string& path, std::uint64_t offset, const byte_buffer& bytes)
{
    int fd = ::open(path.c_str(), O_RDWR | O_EXCL | O_CLOEXEC);
    check(fd >= 0, "raw scratch open");
    auto n = ::pwrite(fd, bytes.data(), bytes.size(), offset);
    auto flushed = ::fsync(fd);
    ::close(fd);
    check(n == static_cast<ssize_t>(bytes.size()) && flushed == 0, "raw scratch write");
}

byte_buffer raw_read(const std::string& path, std::uint64_t offset, std::size_t count)
{
    int fd = ::open(path.c_str(), O_RDONLY | O_EXCL | O_CLOEXEC);
    check(fd >= 0, "raw scratch read open");
    byte_buffer b(count);
    auto n = ::pread(fd, b.data(), b.size(), offset);
    ::close(fd);
    check(n == static_cast<ssize_t>(count), "raw scratch read");
    return b;
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        check(argc == 2 && geteuid() == 0 && std::filesystem::exists("/etc/taushora-disposable-vm"), "VM root guard");
        auto product = read_text("/sys/class/dmi/id/product_name");
        check(
            product.find("QEMU") != std::string::npos || product.find("KVM") != std::string::npos
                || product.find("Standard PC") != std::string::npos,
            "QEMU guard"
        );
        auto config = std::filesystem::canonical(argv[1]);
        check(
            config.parent_path() == "/sys/kernel/config/nullb"
                && config.filename().string().starts_with("taushora-linux-"),
            "owned null_blk configuration required"
        );
        check(
            read_text(config / "memory_backed") == "1" && read_text(config / "power") == "1",
            "powered memory-backed scratch required"
        );
        auto path = "/dev/" + config.filename().string();
        if (!std::filesystem::exists(path))
        {
            path = "/dev/nullb" + read_text(config / "index");
        }
        raw_write(path, 0, byte_buffer(4096, 17));
        rejects([&] { linux_zoned_device::create_empty(path); });
        check(raw_read(path, 0, 4096) == byte_buffer(4096, 17), "format refusal preserves bytes");
        raw_write(path, 0, byte_buffer(4096));
        raw_write(path, 8 * 1024 * 1024, byte_buffer(4096, 19));
        rejects([&] { linux_zoned_device::create_empty(path); });
        check(
            raw_read(path, 8 * 1024 * 1024, 4096) == byte_buffer(4096, 19),
            "format refusal preserves sequential data"
        );
        int initial = ::open(path.c_str(), O_RDWR | O_EXCL | O_CLOEXEC);
        check(initial >= 0, "scratch reset open");
        blk_zone_range range{8 * 2048, 8 * 2048};
        auto reset = ioctl(initial, BLKRESETZONE, &range);
        ::close(initial);
        check(reset == 0, "scratch initial reset");
        auto d = linux_zoned_device::create_empty(path);
        auto id = d->identity();
        auto g = d->geometry();
        auto zone = g.zone_blocks * g.block_size, capacity = g.capacity_blocks * g.block_size;
        check(g.max_open == 2 && g.max_active == 3 && capacity < zone, "finite test geometry");
        check(d->report_zones().size() == 4, "zone count excludes conventional prefix");
        rejects([&] { linux_zoned_device::open(path, true); });
        rejects([&] { linux_zoned_device::open(path); });
        char temporary[] = "/tmp/taushora-linux-alias-XXXXXX";
        auto directory = mkdtemp(temporary);
        check(directory, "alias directory");
        auto alias = std::string(directory) + "/device";
        struct stat st{};
        check(
            stat(path.c_str(), &st) == 0 && mknod(alias.c_str(), S_IFBLK | 0600, st.st_rdev) == 0,
            "independent device-node alias"
        );
        rejects([&] { linux_zoned_device::open(alias, true); });
        std::filesystem::remove_all(directory);
        auto meta = d->metadata();
        meta->write(0, byte_buffer(8192, 37));
        meta->write(509, byte_buffer(4103, 91));
        meta->flush();
        byte_buffer expected(8192, 37);
        std::fill(expected.begin() + 509, expected.begin() + 4612, 91);
        check(meta->read(0, 8192) == expected, "unaligned metadata preserves both neighboring sectors");
        check(d->nonempty_zones().empty(), "empty inventory after format");
        rejects([&] { d->report_zone(4); });
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        batch_reports = 0;
#endif
        byte_buffer data(g.block_size, 73);
        d->write(0, data);
        d->flush();
        auto dirty = d->nonempty_zones();
        check(
            dirty.size() == 1 && dirty.at(0).wp == data.size() && d->report_zone(0).state == dirty.at(0).state,
            "first write enters writer inventory"
        );
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        check(batch_reports == 0, "opening a writable band and checking inventory must not scan all zones");
#endif
        check(
            d->read(0, data.size()) == data && d->report_zones()[0].wp == data.size(),
            "direct data and kernel write pointer"
        );
        rejects([&] { d->write(0, data); });
        rejects([&] { d->write(data.size(), byte_buffer(1)); });
        d->manage_zone(0, zone_op::close);
        check(d->report_zones()[0].state == zone_state::closed, "close state");
        d->manage_zone(1, zone_op::open);
        d->manage_zone(2, zone_op::open);
        rejects([&] { d->manage_zone(0, zone_op::open); });
        d->manage_zone(2, zone_op::close);
        // Empty explicit-open close frees an active slot; kernel state is authority.
        auto after_close = d->nonempty_zones();
        auto closed = d->report_zone(2);
        check(
            after_close.contains(2) == (closed.state != zone_state::empty),
            "closing an unwritten open zone records the kernel state"
        );
        if (closed.state == zone_state::closed)
        {
            d->manage_zone(2, zone_op::reset);
        }
        d->manage_zone(0, zone_op::open);
        d->manage_zone(0, zone_op::close);
        d->write(zone, data);
        d->manage_zone(1, zone_op::close);
        d->write(2 * zone, data);
        d->manage_zone(2, zone_op::close);
        rejects([&] { d->write(3 * zone, data); });
        rejects([&] { d->write_run(3 * zone, byte_buffer(capacity), false); });
        check(d->report_zone(3).wp == 0, "full-zone run respects transient active budget");
        check(d->write_enabled(), "preflight rejection does not poison device");
        d->manage_zone(0, zone_op::finish);
        check(
            d->report_zones()[0].wp == capacity && d->report_zones()[0].state == zone_state::full,
            "finish capacity normalization"
        );
        rejects([&] { d->write(capacity, data); });
        d->manage_zone(0, zone_op::reset);
        check(d->report_zones()[0].wp == 0 && d->report_zones()[0].state == zone_state::empty, "reset state");
        check(!d->nonempty_zones().contains(0), "reset removes the physical band from inventory");
        byte_buffer run(capacity, 113);
        run.back() = 114;
        rejects([&] { d->write(0, run); }); // Single-command API retains its 2 MiB limit.
        rejects([&] { d->write_run(0, byte_buffer(capacity + g.block_size), false); });
        rejects([&] { d->write_run(g.block_size, run, false); });
        check(d->report_zone(0).wp == 0 && d->write_enabled(), "rejected member runs leave the band usable");
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        single_reports = 0;
#endif
        d->write_run(0, run, true);
        d->verify_run(0, run);
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        check(single_reports == 1, "whole member write checks physical pointer once");
#endif
        run.back() ^= 1;
        bool corrupt = false;
        try
        {
            d->verify_run(0, run);
        }
        catch (const error& e)
        {
            corrupt = e.code == errc::corrupt;
        }
        check(corrupt, "member verification compares the final sector");
        run.back() ^= 1;
        rejects([&] { d->verify_run(g.block_size, run); });
        check(
            d->report_zones()[0].state == zone_state::full && d->report_zones()[0].wp == capacity,
            "natural full at reduced capacity"
        );
        rejects([&] { d->write(capacity - g.block_size, byte_buffer(g.block_size * 2)); });
        auto child = fork();
        check(child >= 0, "fork");
        if (!child)
        {
            try
            {
                if (d->write_enabled() || meta->write_enabled())
                {
                    _exit(2);
                }
                d->manage_zone(0, zone_op::reset);
                _exit(3);
            }
            catch (const error&)
            {
                _exit(0);
            }
        }
        int status = 0;
        check(
            waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "fork writer guard"
        );
        d->flush();
        meta.reset();
        d.reset();
        d = linux_zoned_device::open(path, true);
        d->verify_run(0, run);
        auto recovered = d->nonempty_zones();
        check(
            recovered.size() == 3 && recovered.at(0).state == zone_state::full && recovered.at(1).wp == data.size()
                && recovered.at(2).wp == data.size(),
            "new writer discovers previously closed and full bands"
        );
        d.reset();
        d = linux_zoned_device::open(path);
        check(d->identity() == id && d->metadata()->read(0, 8192) == expected, "reopen identity and RMW persistence");
        check(d->read(0, 4096) == byte_buffer(4096, 113), "reopen full data");
        rejects([&] { d->manage_zone(0, zone_op::reset); });
        d.reset();
        rejects([&] { linux_zoned_device::create_empty(path); });
        auto first = raw_read(path, 0, 4096), second = raw_read(path, 4096, 4096);
        raw_write(path, 4096, byte_buffer(4096));
        d = linux_zoned_device::open(path);
        check(d->identity() == id, "one bootstrap loss");
        d.reset();
        auto payload = unframe(first);
        payload.back() ^= 1;
        auto conflict = frame(payload);
        conflict.resize(4096);
        raw_write(path, 4096, conflict);
        rejects([&] { linux_zoned_device::open(path); });
        raw_write(path, 4096, second);
        d = linux_zoned_device::open(path, true);
        for (std::uint32_t i = 0; i < 4; ++i)
        {
            d->manage_zone(i, zone_op::reset);
        }
        d->flush();
        d.reset();
        std::cout
            << "PASS Linux adapter " << g.block_size << "-byte sectors: " << checks
            << " assertions; direct I/O, metadata RMW, exclusive open, budgets, full/reset, fork, bootstrap recovery\n";
    }
    catch (const std::exception& e)
    {
        std::cerr << "FAIL after " << checks << " assertions: " << e.what() << '\n';
        return 1;
    }
}
