// Invoked only by linux-zoned.py on newly created, memory-backed null_blk devices.
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/io/engine.hpp>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <utility>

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
    check(std::in_range<off_t>(offset), "raw scratch write offset");
    int fd = ::open(path.c_str(), O_RDWR | O_EXCL | O_CLOEXEC);
    check(fd >= 0, "raw scratch open");
    auto n = ::pwrite(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
    auto flushed = ::fsync(fd);
    ::close(fd);
    check(std::cmp_equal(n, bytes.size()) && flushed == 0, "raw scratch write");
}

// Runs `requests` on `q` at once and waits for all of them.
void run_all(io::queue& q, std::span<io::request> requests)
{
    std::size_t done = 0;
    for (auto& r : requests)
    {
        r.done = [](io::request& c) noexcept { ++*static_cast<std::size_t*>(c.context); };
        r.context = &done;
        q.submit(r);
    }
    while (done < requests.size())
    {
        q.reap(true);
    }
}

io::request make(io::opcode op, std::uint64_t offset, std::span<std::uint8_t> data)
{
    io::request r;
    r.op = op;
    r.offset = offset;
    r.data = data;
    return r;
}

// The io_uring queue (RFC 0023 S1-10) on both views of a member whose zones are all empty: aligned
// requests go to the ring, a band's writes keep their submission order, the submitted write pointer
// refuses a stale offset before submission, flushes go to the ring and zone operations and unaligned
// metadata writes to the helper. Last, a write the kernel fails poisons the member before the band's
// next write begins. Reopens `d` writable with every zone reset. Returns false when io_uring is
// unavailable.
bool ring_checks(std::shared_ptr<linux_zoned_device>& d, const std::string& path)
{
    if (!io::uring_available())
    {
        return false;
    }
    io::engine engine; // automatic: Linux members get io_uring
    auto& data = engine.queue_for(d);
    check(data.depth() == 32, "automatic gives a Linux member an io_uring queue");
    // The queue already exists. Enabling the member must cover future
    // physical attempts from both queues and their synchronous helpers.
    d->io_timing().enable();
    const auto& g = d->geometry();
    const std::size_t block = g.block_size;
    const auto zone = g.zone_blocks * block;
    void* memory = nullptr;
    check(posix_memalign(&memory, 4096, 16 * block) == 0, "aligned ring buffer");
    const std::span<std::uint8_t> buffer(static_cast<std::uint8_t*>(memory), 16 * block);
    for (std::size_t i = 0; i < buffer.size(); ++i)
    {
        buffer[i] = static_cast<std::uint8_t>(i / block + 1);
    }
    // Eight writes to zone 1 and one to zone 2, submitted together, some FUA.
    std::vector<io::request> writes;
    for (std::size_t i = 0; i < 8; ++i)
    {
        writes.push_back(make(io::opcode::write, zone + i * block, buffer.subspan(i * block, block)));
        writes.back().fua = i % 3 == 0;
    }
    writes.push_back(make(io::opcode::write, 2 * zone, buffer.subspan(8 * block, 8 * block)));
    run_all(data, writes);
    for (const auto& r : writes)
    {
        check(r.result.has_value() && r.transferred == r.data.size(), "ring writes complete in full");
    }
    check(d->report_zone(1).wp == 8 * block && d->report_zone(2).wp == 8 * block, "kernel write pointers");
    // The submitted pointer refuses a write behind it without poisoning the member.
    std::vector<io::request> stale{make(io::opcode::write, zone, buffer.subspan(0, block))};
    run_all(data, stale);
    check(stale[0].result.code() == errc::invalid && d->write_enabled(), "stale offset refused before submission");
    // Reads and a flush through the ring, then finish and reset through the helper.
    void* back = nullptr;
    check(posix_memalign(&back, 4096, 16 * block) == 0, "aligned read buffer");
    const std::span<std::uint8_t> read(static_cast<std::uint8_t*>(back), 16 * block);
    std::vector<io::request> reads{
        make(io::opcode::read, zone, read.subspan(0, 8 * block)),
        make(io::opcode::read, 2 * zone, read.subspan(8 * block, 8 * block)),
        make(io::opcode::flush, 0, {})
    };
    run_all(data, reads);
    check(
        reads[0].result.has_value() && reads[2].result.has_value() && std::ranges::equal(read, buffer),
        "ring reads return the ring writes"
    );
    std::vector<io::request> zones{make(io::opcode::zone_finish, 1, {}), make(io::opcode::zone_reset, 2, {})};
    run_all(data, zones);
    check(
        zones[0].result.has_value() && zones[1].result.has_value() && d->report_zone(1).state == zone_state::full
            && d->report_zone(2).wp == 0,
        "zone operations through the helper"
    );
    std::vector<io::request> after_reset{make(io::opcode::write, 2 * zone, buffer.subspan(0, block))};
    run_all(data, after_reset);
    check(after_reset[0].result.has_value() && d->report_zone(2).wp == block, "a reset band takes writes again");
    // The metadata view: an aligned write on the ring, an unaligned one through the helper's RMW.
    auto& meta = engine.queue_for(d->metadata());
    std::vector<io::request> metadata{
        make(io::opcode::write, 8 * block, buffer.subspan(0, 2 * block)),
        make(io::opcode::write, 16 * block + 3, buffer.subspan(block + 5, 7))
    };
    metadata[0].fua = true;
    run_all(meta, metadata);
    auto stored = d->metadata()->read(8 * block, 8 * block + 10);
    check(
        metadata[0].result.has_value() && metadata[1].result.has_value()
            && std::equal(stored.begin(), stored.begin() + 2 * static_cast<std::ptrdiff_t>(block), buffer.begin())
            && std::equal(stored.end() - 7, stored.end(), buffer.begin() + static_cast<std::ptrdiff_t>(block) + 5),
        "metadata ring and helper writes"
    );
    // Finish zone 3 behind the adapter's back (a shared, non-exclusive descriptor), so its submitted
    // pointer is stale: the kernel fails the next write, which poisons the member before the band's
    // following write begins, so that one is refused and never submitted. The scratch has one
    // conventional zone, so zone 3 starts at byte 4 * zone.
    std::vector<io::request> trusted{make(io::opcode::write, 3 * zone, buffer.subspan(0, block))};
    run_all(data, trusted);
    check(trusted[0].result.has_value(), "zone 3 pointer trusted");
    const int shared = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    check(shared >= 0, "shared scratch open");
    blk_zone_range range{4 * zone / 512, zone / 512};
    const auto finished = ioctl(shared, BLKFINISHZONE, &range);
    ::close(shared);
    check(finished == 0, "finish behind the adapter");
    std::vector<io::request> doomed{
        make(io::opcode::write, 3 * zone + block, buffer.subspan(0, block)),
        make(io::opcode::write, 3 * zone + 2 * block, buffer.subspan(block, block))
    };
    run_all(data, doomed);
    check(
        doomed[0].result.code() == errc::io && doomed[1].result.code() == errc::read_only && !d->write_enabled(),
        "a kernel write failure stops the band's queued writes"
    );
    const auto counters = d->io_timing().snapshot();
    const auto attempts = [&](member_io_op op) { return counters[static_cast<std::size_t>(op)]; };
    const auto writes_done = attempts(member_io_op::data_write);
    check(
        writes_done.calls == 9 && writes_done.failures == 1 && writes_done.failed_bytes == block
            && writes_done.bytes == 15 * block && writes_done.total_ns >= writes_done.max_ns && writes_done.max_ns,
        "count the kernel failure once and exclude both preflight refusals"
    );
    check(
        attempts(member_io_op::data_fua).calls == 3 && attempts(member_io_op::data_fua).bytes == 3 * block
            && attempts(member_io_op::data_read).calls == 2 && attempts(member_io_op::data_read).bytes == 16 * block,
        "aligned ring reads and durable writes"
    );
    check(
        attempts(member_io_op::metadata_fua).bytes == 2 * block && attempts(member_io_op::metadata_write).bytes == block
            && attempts(member_io_op::metadata_read).bytes == 10 * block,
        "shared timing includes the helper's aligned metadata RMW exactly once"
    );
    check(
        attempts(member_io_op::flush).calls == 1 && attempts(member_io_op::zone_reset).calls == 1
            && attempts(member_io_op::zone_finish).calls == 1 && attempts(member_io_op::zone_report).calls,
        "ring flush and zone commands through the helper"
    );
    engine.release(d.get());
    engine.release(d->metadata().get());
    std::free(memory);
    std::free(back);
    d.reset();
    d = linux_zoned_device::open(path, true);
    for (std::uint32_t i = 0; i < 4; ++i)
    {
        d->manage_zone(i, zone_op::reset);
    }
    return true;
}

byte_buffer raw_read(const std::string& path, std::uint64_t offset, std::size_t count)
{
    check(std::in_range<off_t>(offset), "raw scratch read offset");
    int fd = ::open(path.c_str(), O_RDONLY | O_EXCL | O_CLOEXEC);
    check(fd >= 0, "raw scratch read open");
    byte_buffer b(count);
    auto n = ::pread(fd, b.data(), b.size(), static_cast<off_t>(offset));
    ::close(fd);
    check(std::cmp_equal(n, count), "raw scratch read");
    return b;
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const bool require_uring = argc == 3 && std::string_view(argv[2]) == "--require-uring";
        check(
            (argc == 2 || require_uring) && geteuid() == 0 && std::filesystem::exists("/etc/taushora-disposable-vm"),
            "VM root guard"
        );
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
        raw_write(path, 8_MiB, byte_buffer(4096, 19));
        rejects([&] { linux_zoned_device::create_empty(path); });
        check(raw_read(path, 8_MiB, 4096) == byte_buffer(4096, 19), "format refusal preserves sequential data");
        int initial = ::open(path.c_str(), O_RDWR | O_EXCL | O_CLOEXEC);
        check(initial >= 0, "scratch reset open");
        blk_zone_range range{8_MiB / 512, 8_MiB / 512};
        auto reset = ioctl(initial, BLKRESETZONE, &range);
        ::close(initial);
        check(reset == 0, "scratch initial reset");
        auto d = linux_zoned_device::create_empty(path);
        auto id = d->identity();
        auto g = d->geometry();
        auto zone = g.zone_blocks * g.block_size;
        auto capacity = g.capacity_blocks * g.block_size;
        check(g.max_open == 2 && g.max_active == 3 && capacity < zone, "finite test geometry");
        check(d->report_zones().size() == 4, "zone count excludes conventional prefix");
        rejects([&] { linux_zoned_device::open(path, true); });
        rejects([&] { linux_zoned_device::open(path); });
        char temporary[] = "/tmp/taushora-linux-alias-XXXXXX";
        auto* directory = mkdtemp(temporary);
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
        const auto disabled = d->io_timing().snapshot();
        check(std::ranges::none_of(disabled, [](const auto& op) { return op.calls; }), "member timing defaults off");
        d->io_timing().enable();
        rejects([&] { d->report_zone(4); });
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        batch_reports = 0;
#endif
        byte_buffer data(g.block_size, 73);
        d->write(0, data);
        d->flush();
        auto dirty = d->nonempty_zones();
        std::array<reclaim_observation, 2> inventory{};
        d->merge_inventory(inventory, 1U << 9);
        const bool open =
            dirty.at(0).state == zone_state::implicit_open || dirty.at(0).state == zone_state::explicit_open;
        check(
            inventory[0].present && inventory[0].open == (open ? 1U << 9 : 0U) && !inventory[1].present,
            "cached writer inventory must preserve open state"
        );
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
        for (auto op :
             {member_io_op::data_read,
              member_io_op::data_write,
              member_io_op::flush,
              member_io_op::zone_report,
              member_io_op::zone_open,
              member_io_op::zone_close,
              member_io_op::zone_finish,
              member_io_op::zone_reset})
        {
            const auto stat = d->io_timing().snapshot()[static_cast<std::size_t>(op)];
            check(stat.calls && stat.total_ns >= stat.max_ns && stat.max_ns, "missing synchronous member attempt");
        }
        d->io_timing().enable(false);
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
        check(single_reports == 0, "a reported band's submitted pointer replaces the per-write report");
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
        rejects([&] { d->write(capacity - g.block_size, byte_buffer(std::size_t{g.block_size} * 2)); });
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
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        single_reports = 0;
#endif
        d->write(zone + data.size(), data);
        d->write(zone + 2 * data.size(), data);
#ifdef TAUSHORA_TEST_REPORT_BUDGET
        check(single_reports == 1, "after reopen a band is reported once, then its submitted pointer is trusted");
#endif
        check(d->report_zone(1).wp == 3 * data.size(), "writes after reopen");
        d.reset();
        d = linux_zoned_device::open(path);
        check(d->identity() == id && d->metadata()->read(0, 8192) == expected, "reopen identity and RMW persistence");
        check(d->read(0, 4096) == byte_buffer(4096, 113), "reopen full data");
        rejects([&] { d->manage_zone(0, zone_op::reset); });
        d.reset();
        rejects([&] { linux_zoned_device::create_empty(path); });
        auto first = raw_read(path, 0, 4096);
        auto second = raw_read(path, 4096, 4096);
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
        const bool ring = ring_checks(d, path);
        check(ring || !require_uring, "io_uring required but unavailable");
        d->flush();
        d.reset();
        std::cout
            << "PASS Linux adapter " << g.block_size << "-byte sectors: " << checks
            << " assertions; direct I/O, metadata RMW, exclusive open, budgets, full/reset, fork, bootstrap recovery; "
            << (ring ? "io_uring queue" : "io_uring unavailable") << '\n';
    }
    catch (const std::exception& e)
    {
        std::cerr << "FAIL after " << checks << " assertions: " << e.what() << '\n';
        return 1;
    }
}
