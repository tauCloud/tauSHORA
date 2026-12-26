// RFC 0023 S1-10: the io_uring backend on regular files. Without the backend (the xmake option `uring`)
// or when the kernel refuses io_uring, the cases check the fallback and say so.
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/member_timing.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <chrono>
#include <cstdlib>
#include <map>
#include <set>
#include <thread>

#include <fcntl.h>
#include <unistd.h>

namespace tau::shora::test
{
namespace
{
struct tally
{
    std::size_t done = 0;
    std::thread::id thread;

    static void complete(io::request& r) noexcept
    {
        auto& t = *static_cast<tally*>(r.context);
        ++t.done;
        t.thread = std::this_thread::get_id();
    }
};

io::request make(io::opcode op, std::uint64_t offset, std::span<std::uint8_t> data, tally& t, bool fua = false)
{
    io::request r;
    r.op = op;
    r.fua = fua;
    r.offset = offset;
    r.data = data;
    r.done = &tally::complete;
    r.context = &t;
    return r;
}

void drain(io::queue& q, const tally& t, std::size_t count)
{
    for (int i = 0; t.done < count; ++i)
    {
        check(i < 100000, "the queue completes its requests");
        q.reap(true);
    }
}

bool unavailable(const char* name)
{
    if (io::uring_available())
    {
        return false;
    }
    check(std::getenv("TAU_SHORA_REQUIRE_URING") == nullptr, "TAU_SHORA_REQUIRE_URING: io_uring is unavailable");
    std::cout << "  " << name << ": io_uring backend not built in or refused by the kernel; fallback only\n";
    return true;
}

// A regular file posing as a zoned device with descriptor access, whose 64 KiB bands are its zones. It
// counts the writes and zone operations in progress per band, on the ring (begin_write to end_write) or
// the helper (write, manage_zone), and records each band's order (a zone operation as `zone_mark`). A
// chosen write fails with a device error or throws a power cut. Like a Linux member, it refuses writes to
// a band after one failed; with `broken_fd` the ring gets a read-only descriptor, so ring writes fail in
// the kernel.
class banded_file final
    : public zoned_device
    , public direct_access
    , public member_io_source
{
    mutable member_io_timing timing_;

public:
    member_io_timing& io_timing() const noexcept override
    {
        return timing_;
    }

    static constexpr std::uint64_t band_bytes = 64_KiB;
    static constexpr std::uint64_t zone_mark = UINT64_MAX;

    banded_file(std::shared_ptr<file_device> inner, const std::string& path)
        : inner_(std::move(inner))
        , read_only_(::open(path.c_str(), O_RDONLY | O_CLOEXEC))
    {
        require(read_only_ >= 0, errc::io, "read-only descriptor");
        geometry_.block_size = 512;
        geometry_.zone_blocks = band_bytes / 512;
        geometry_.capacity_blocks = band_bytes / 512;
    }

    banded_file(const banded_file&) = delete;
    banded_file& operator=(const banded_file&) = delete;
    banded_file(banded_file&&) = delete;
    banded_file& operator=(banded_file&&) = delete;

    ~banded_file() override
    {
        ::close(read_only_);
    }

    const physical_geometry& geometry() const override
    {
        return geometry_;
    }

    std::vector<physical_zone> report_zones() const override
    {
        return {};
    }

    // Slow, so that a write overlapping it would be seen.
    void manage_zone(std::uint32_t zone, zone_op /*operation*/) override
    {
        record(zone, zone_mark);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const std::scoped_lock lock(mutex_);
        --in_flight_[zone];
    }

    const std::string& identity() const override
    {
        return inner_->identity();
    }

    std::uint64_t size() const override
    {
        return inner_->size();
    }

    bool independent_member_io() const override
    {
        return true;
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return inner_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        enter(offset);
        try
        {
            inner_->write(offset, bytes);
        }
        catch (...)
        {
            end_write(offset, false);
            throw;
        }
        end_write(offset, true);
    }

    void flush() override
    {
        inner_->flush();
    }

    int descriptor() const override
    {
        return broken_fd.load() ? read_only_ : inner_->descriptor();
    }

    std::uint32_t alignment() const override
    {
        return 512;
    }

    std::uint32_t write_band(std::uint64_t offset) const override
    {
        return static_cast<std::uint32_t>(offset / band_bytes);
    }

    std::uint64_t begin_read(std::uint64_t offset, std::size_t length) const override
    {
        return inner_->begin_read(offset, length);
    }

    std::uint64_t begin_write(std::uint64_t offset, std::size_t length) override
    {
        enter(offset);
        return inner_->begin_write(offset, length);
    }

    void end_write(std::uint64_t offset, bool ok) noexcept override
    {
        const std::scoped_lock lock(mutex_);
        --in_flight_[offset / band_bytes];
        if (!ok)
        {
            failed_.insert(offset / band_bytes);
        }
    }

    std::uint64_t begin_flush() override
    {
        return inner_->begin_flush();
    }

    void end_flush(std::uint64_t token, bool ok) noexcept override
    {
        inner_->end_flush(token, ok);
    }

    std::uint32_t max_per_band = 0;
    std::map<std::uint64_t, std::vector<std::uint64_t>> order;
    std::uint64_t fail_at = UINT64_MAX;
    std::uint64_t cut_at = UINT64_MAX;
    std::atomic<bool> broken_fd{false};

private:
    void enter(std::uint64_t offset)
    {
        {
            const std::scoped_lock lock(mutex_);
            require(offset != fail_at, errc::invalid, "scripted write failure");
            require(!failed_.contains(offset / band_bytes), errc::read_only, "band needs recovery");
            if (offset == cut_at)
            {
                throw power_cut_event();
            }
        }
        record(offset / band_bytes, offset);
    }

    void record(std::uint64_t band, std::uint64_t entry)
    {
        const std::scoped_lock lock(mutex_);
        max_per_band = std::max(max_per_band, ++in_flight_[band]);
        order[band].push_back(entry);
    }

    std::shared_ptr<file_device> inner_;
    int read_only_;
    physical_geometry geometry_;
    std::set<std::uint64_t> failed_;
    std::mutex mutex_;
    std::map<std::uint64_t, std::uint32_t> in_flight_;
};

// Reads, writes, FUA writes and flushes on a regular file, from one or several submitting threads;
// failures; abandon and stop with requests in the kernel; and the fallback of automatic.
void uring_file_queue()
{
    temp_directory dir;
    auto file = file_device::create((dir.path / "member").string(), 1_MiB);
    {
        io::engine automatic;
        check(automatic.queue_for(file).depth() == 1, "automatic keeps file devices inline");
    }

    struct counter final : io::ring_observer
    {
        std::atomic<unsigned> writes{0};

        void sample(const storage_device&, io::opcode op, std::uint64_t) noexcept override
        {
            if (op == io::opcode::write)
            {
                ++writes;
            }
        }
    };

    auto observed = std::make_shared<counter>();
    io::engine engine(io::backend::uring, 0, 8, observed);
    auto& q = engine.queue_for(file);
    if (unavailable("uring file queue"))
    {
        check(
            q.depth() == 1 && engine.queues_created().inline_queues == 1 && engine.queues_created().uring == 0,
            "uring falls back to inline without io_uring"
        );
        return;
    }
    check(engine.queues_created().uring == 1, "a successful ring setup counts as uring");
    check(q.depth() == 8 && q.flush_domain() == file.get(), "a ring of the engine's depth");
    std::vector<byte_buffer> buffers;
    buffers.reserve(64);
    std::vector<io::request> requests(64);
    tally t;
    for (std::size_t i = 0; i < requests.size(); ++i)
    {
        buffers.emplace_back(4096, static_cast<std::uint8_t>(i + 1));
        requests[i] = make(io::opcode::write, i * 4096, buffers[i], t, i % 4 == 0);
        q.submit(requests[i]);
    }
    drain(q, t, requests.size());
    check(t.done == requests.size() && t.thread == std::this_thread::get_id(), "completions run on the reaper");
    for (const auto& r : requests)
    {
        check(r.result.has_value() && r.transferred == 4096, "every write completed once, in full");
    }
    check(observed->writes == requests.size(), "one timing sample per ring write");
    const auto flushes = file->flush_count();
    io::request_timing sample;
    io::batch flush(engine);
    flush.add(q, io::opcode::flush);
    flush.time_last(sample);
    flush.run();
    check(
        sample.submitted <= sample.started && sample.started < sample.finished,
        "time the queue before SQE preparation and service through CQE"
    );
    check(file->flush_count() == flushes + 1, "a ring flush keeps the device's flush counters");
    check(file->read(63ULL * 4096, 4096) == buffers[63], "the data reached the file");

    // Reads back, with the requests above reused.
    std::vector<byte_buffer> read(64, byte_buffer(4096));
    for (std::size_t i = 0; i < requests.size(); ++i)
    {
        requests[i] = make(io::opcode::read, i * 4096, read[i], t);
        q.submit(requests[i]);
    }
    drain(q, t, 128);
    check(read == buffers, "reads return what the writes stored");

    // Failures are reported in the request: out of range, a zone operation on a file, a read-only file.
    auto bad = make(io::opcode::read, 1_MiB, read[0], t);
    auto zone = make(io::opcode::zone_reset, 0, {}, t);
    q.submit(bad);
    q.submit(zone);
    drain(q, t, 130);
    check(bad.result.code() == errc::bounds && zone.result.code() == errc::unsupported, "failures complete");
    {
        engine.release(file.get());
        file.reset();
        auto reader = file_device::open((dir.path / "member").string());
        io::engine ro(io::backend::uring, 0, 4);
        auto write = make(io::opcode::write, 0, buffers[0], t);
        ro.queue_for(reader).submit(write);
        drain(ro.queue_for(reader), t, 131);
        check(write.result.code() == errc::read_only, "a read-only file refuses ring writes");
    }

    // Several submitting threads, each reaping the queue for its own completions (S1-11).
    file = file_device::open((dir.path / "member").string(), true);
    io::engine shared(io::backend::uring, 0, 8);
    auto& sq = shared.queue_for(file);
    tally many;
    std::vector<io::request> concurrent(128);
    std::vector<tally> own(4);
    std::vector<std::thread::id> ids(4);
    std::vector<std::thread> submitters;
    submitters.reserve(4);
    for (std::size_t thread = 0; thread < 4; ++thread)
    {
        submitters.emplace_back(
            [&, thread]
            {
                ids[thread] = std::this_thread::get_id();
                for (std::size_t i = thread * 32; i < thread * 32 + 32; ++i)
                {
                    concurrent[i] = make(io::opcode::write, i * 4096, buffers[i % 64], own[thread]);
                    sq.submit(concurrent[i]);
                }
                for (int spins = 0; own[thread].done < 32 && spins < 1000; ++spins)
                {
                    sq.reap(true);
                }
            }
        );
    }
    for (auto& s : submitters)
    {
        s.join();
    }
    for (std::size_t thread = 0; thread < 4; ++thread)
    {
        check(own[thread].done == 32 && own[thread].thread == ids[thread], "each submitter reaps its own");
    }
    check(file->read(127ULL * 4096, 4096) == buffers[63], "concurrent submissions all complete");

    // abandon_all returns only once the kernel is done with the buffers, delivers nothing afterwards and
    // leaves the queue usable.
    for (auto& r : concurrent)
    {
        r.done = &tally::complete;
        r.context = &many;
        sq.submit(r);
    }
    shared.abandon_all();
    const auto settled = many.done;
    check(sq.reap(true) == 0 && many.done == settled, "abandoned requests never complete");
    auto again = make(io::opcode::read, 0, read[0], many);
    sq.submit(again);
    drain(sq, many, settled + 1);
    check(again.result.has_value() && read[0] == buffers[0], "the queue works after abandon");

    // release() stops the ring with requests in the kernel; none completes afterwards.
    for (auto& r : concurrent)
    {
        r.op = io::opcode::read;
        sq.submit(r);
    }
    shared.release(file.get());
    check(many.done == settled + 1 && file.use_count() == 1, "a stopped ring delivers nothing");
}

// Writes to one band never overlap, on the ring or the helper, and keep their submission order; a
// device error fails only its request; a power cut becomes the engine's cut and the batch rethrows it.
void uring_band_order()
{
    temp_directory dir;
    const auto path = (dir.path / "member").string();
    auto device = std::make_shared<banded_file>(file_device::create(path, 1_MiB), path);
    io::engine engine(io::backend::uring, 0, 16);
    auto& q = engine.queue_for(device);
    if (unavailable("uring band order"))
    {
        return;
    }
    auto& timing = device->io_timing();
    timing.enable();
    constexpr std::size_t bands = 4;
    constexpr std::size_t per_band = 8;
    // Buffers 512-byte aligned for the ring, except every third, which the helper writes synchronously.
    byte_buffer storage((bands * per_band + 1) * 8192);
    auto* base = storage.data() + ((512 - reinterpret_cast<std::uintptr_t>(storage.data()) % 512) % 512);
    std::vector<io::request> requests(bands * per_band);
    tally t;
    for (std::size_t i = 0; i < per_band; ++i)
    {
        for (std::size_t band = 0; band < bands; ++band)
        {
            const auto n = i * bands + band;
            const std::span<std::uint8_t> bytes(base + n * 8192 + (n % 3 == 0 ? 1 : 0), 4096);
            std::ranges::fill(bytes, static_cast<std::uint8_t>(n + 1));
            requests[n] = make(io::opcode::write, band * banded_file::band_bytes + i * 4096, bytes, t, i % 2 == 0);
            q.submit(requests[n]);
        }
    }
    drain(q, t, requests.size());
    check(device->max_per_band == 1, "one write in progress per band");
    const auto stats = [&](member_io_op op) { return timing.snapshot()[static_cast<std::size_t>(op)]; };
    const auto ordinary = stats(member_io_op::data_write);
    const auto durable = stats(member_io_op::data_fua);
    const auto paths = engine.paths();
    check(
        ordinary.calls + durable.calls == paths.ring_writes && durable.calls == paths.ring_fua
            && ordinary.bytes == 4096 * ordinary.calls && durable.bytes == 4096 * durable.calls,
        "only aligned ring writes are measured here, not helper dispatches"
    );

    for (const auto& [band, offsets] : device->order)
    {
        check(offsets.size() == per_band && std::ranges::is_sorted(offsets), "each band in submission order");
    }
    for (std::size_t n = 0; n < requests.size(); ++n)
    {
        check(requests[n].result.has_value(), "every banded write succeeded");
        check(device->read(requests[n].offset, 4096) == byte_buffer(4096, static_cast<std::uint8_t>(n + 1)), "data");
    }

    // A device error fails its write only, on the ring or the helper; the band's next write still runs.
    for (const std::size_t shift : {0, 1})
    {
        const std::span<std::uint8_t> refused(base + shift, 4096);
        device->fail_at = (3 + shift) * banded_file::band_bytes;
        auto failing = make(io::opcode::write, device->fail_at, refused, t);
        auto next = make(io::opcode::write, device->fail_at + 4096, refused, t);
        const auto before = t.done;
        q.submit(failing);
        q.submit(next);
        drain(q, t, before + 2);
        check(failing.result.code() == errc::invalid && next.result.has_value(), "a refused write fails alone");
    }

    // A zone operation waits for its band's write and holds back the next one.
    {
        const std::span<std::uint8_t> aligned(base, 4096);
        auto first = make(io::opcode::write, 6 * banded_file::band_bytes, aligned, t);
        auto finish = make(io::opcode::zone_finish, 6, {}, t);
        auto second = make(io::opcode::write, 6 * banded_file::band_bytes + 4096, aligned, t);
        const auto before = t.done;
        q.submit(first);
        q.submit(finish);
        q.submit(second);
        drain(q, t, before + 3);
        check(
            device->max_per_band == 1
                && device->order[6] == std::vector<std::uint64_t>{first.offset, banded_file::zone_mark, second.offset},
            "zone operations join their band's order"
        );
    }

    // A write the kernel fails invalidates its band before the band's next write begins: that one is
    // refused by the device and never reaches the kernel.
    {
        device->broken_fd = true;
        const auto before_write = stats(member_io_op::data_write);
        const std::span<std::uint8_t> aligned(base, 4096);
        auto failing = make(io::opcode::write, 5 * banded_file::band_bytes, aligned, t, true);
        auto next = make(io::opcode::write, 5 * banded_file::band_bytes + 4096, aligned, t);
        const auto before = t.done;
        q.submit(failing);
        q.submit(next);
        drain(q, t, before + 2);
        device->broken_fd = false;
        check(
            failing.result.code() == errc::io && next.result.code() == errc::read_only && device->order[5].size() == 1,
            "a kernel write failure stops the band's queued writes"
        );
        check(device->read(next.offset, 4096) == byte_buffer(4096), "the refused write never reached the file");
        const auto fua = stats(member_io_op::data_fua);
        check(
            fua.failures == 1 && fua.failed_bytes == 4096
                && stats(member_io_op::data_write).calls == before_write.calls,
            "kernel errors are measured and pre-submission refusals are excluded"
        );
    }
    byte_buffer bytes(4096, 9);

    // A power cut from the device is recorded in the engine and rethrown by the batch, once.
    device->cut_at = 2 * banded_file::band_bytes;
    bool cut = false;
    try
    {
        io::batch writes(engine);
        writes.add_write(q, device->cut_at, bytes, true);
        writes.add_write(q, banded_file::band_bytes, bytes, false);
        writes.run();
    }
    catch (const power_cut_event&)
    {
        cut = true;
    }
    check(cut && !engine.cut_pending(), "the batch rethrows the recorded cut");
    device->cut_at = UINT64_MAX;
    io::batch after(engine);
    after.add_write(q, 2 * banded_file::band_bytes + 4096, bytes, false);
    after.add(q, io::opcode::flush);
    after.run();
    check(stats(member_io_op::flush).calls == 1, "ring flush measured once");
    check(device->read(2 * banded_file::band_bytes + 4096, 4096) == bytes, "the engine serves new batches");
}

// A failed ring write (RWF_DSYNC above all) may have consumed the writeback error a later fsync would
// report: the file device fails every later flush.
void failed_ring_write_sticks()
{
    temp_directory dir;
    auto file = file_device::create((dir.path / "member").string(), 64_KiB);
    file->flush();
    file->end_write(0, false);
    rejects([&] { file->flush(); });
    check(!file->flushed_since(0), "no flush proves durability after a failed ring write");
}

// A regular file that asks for 4 KiB-aligned direct I/O, as a Linux member's metadata view does for its
// logical block size: a request that is not aligned takes the queue's helper thread.
class sector_file final
    : public storage_device
    , public direct_access
    , public member_io_source
{
    mutable member_io_timing timing_;

public:
    member_io_timing& io_timing() const noexcept override
    {
        return timing_;
    }

    explicit sector_file(std::shared_ptr<file_device> file)
        : file_(std::move(file))
    {
    }

    const std::string& identity() const override
    {
        return file_->identity();
    }

    std::uint64_t size() const override
    {
        return file_->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return file_->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        file_->write(offset, data);
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        file_->write_fua(offset, data);
    }

    void flush() override
    {
        file_->flush();
    }

    int descriptor() const override
    {
        return file_->descriptor();
    }

    std::uint32_t alignment() const override
    {
        return 4096;
    }

    std::uint32_t write_band(std::uint64_t offset) const override
    {
        return file_->write_band(offset);
    }

    std::uint64_t begin_read(std::uint64_t offset, std::size_t length) const override
    {
        return file_->begin_read(offset, length);
    }

    std::uint64_t begin_write(std::uint64_t offset, std::size_t length) override
    {
        return file_->begin_write(offset, length);
    }

    void end_write(std::uint64_t offset, bool ok) noexcept override
    {
        file_->end_write(offset, ok);
    }

    std::uint64_t begin_flush() override
    {
        return file_->begin_flush();
    }

    void end_flush(std::uint64_t token, bool ok) noexcept override
    {
        file_->end_flush(token, ok);
    }

private:
    std::shared_ptr<file_device> file_;
};

void uring_member_short_read()
{
    if (unavailable("uring member short read"))
    {
        return;
    }
    temp_directory dir;
    const auto file = file_device::create((dir.path / "member").string(), 8192);
    auto device = std::make_shared<sector_file>(file);
    io::engine engine(io::backend::uring);
    auto& q = engine.queue_for(device);
    device->io_timing().enable();
    alignas(4096) std::array<std::uint8_t, 8192> bytes{};
    tally t;
    auto request = make(io::opcode::read, 0, bytes, t);
    q.submit(request);
    drain(q, t, 1);
    check(request.result.has_value(), "metadata read succeeds before truncation");
    check(::ftruncate(file->descriptor(), file_device::data_offset + 4096) == 0, "truncate regular test file");
    request = make(io::opcode::read, 0, bytes, t);
    q.submit(request);
    drain(q, t, 2);
    const auto stats = device->io_timing().snapshot()[static_cast<std::size_t>(member_io_op::metadata_read)];
    check(
        request.result.code() == errc::io && stats.calls == 2 && stats.failures == 1 && stats.bytes == 8192
            && stats.failed_bytes == 8192,
        "a short ring read is a failed physical request"
    );
}

// S1-12a: journal groups are encoded into sector-aligned pool buffers (7.3), so members that submit through
// io_uring take the journal's FUA writes on their rings, not on their helper threads.
void uring_journal_writes()
{
    temp_directory dir;
    auto engine = std::make_shared<io::engine>(io::backend::uring);
    if (unavailable("uring journal writes"))
    {
        return;
    }
    // File-backed metadata that asks for aligned I/O, whose queues are rings, and simulated data members of the same
    // identities.
    auto scheduler = std::make_shared<simulation_scheduler>();
    std::vector<std::shared_ptr<storage_device>> metadata;
    std::vector<std::shared_ptr<zoned_device>> data;
    metadata.reserve(3);
    data.reserve(3);
    for (int i = 0; i < 3; ++i)
    {
        const auto path = (dir.path / ("member-" + std::to_string(i))).string();
        metadata.push_back(
            std::make_shared<sector_file>(file_device::create(path, checkpoint_store::media_size + 16_MiB))
        );
        data.push_back(
            std::make_shared<memory_zoned_device>(
                std::make_shared<zoned_media_image>(
                    metadata.back()->identity(),
                    physical_geometry{512, 4096, 4096, 0, 0},
                    6
                ),
                scheduler
            )
        );
    }
    array_options options;
    options.io = engine;
    stripe_array
        array(checkpoint_store::create(metadata, {raid_layout::raid5, 3}, "uring"), data, 2, 1024, false, options);
    for (const auto& member : metadata)
    {
        dynamic_cast<member_io_source&>(*member).io_timing().enable();
    }
    const auto before = engine->paths();
    for (int i = 0; i < 8; ++i)
    {
        array.append(0, byte_buffer(1536, static_cast<std::uint8_t>(i)));
        array.flush();
    }
    const auto after = engine->paths();
    const auto ring = after.ring_fua - before.ring_fua;
    const auto helper = after.helper_fua - before.helper_fua;
    std::cout << "  journal FUA writes: " << ring << " on the ring, " << helper << " on the helper\n";
    check(ring >= 16 && helper == 0, "journal FUA writes take the ring");
    std::uint64_t calls = 0;
    for (const auto& member : metadata)
    {
        const auto stats = dynamic_cast<member_io_source&>(*member)
                               .io_timing()
                               .snapshot()[static_cast<std::size_t>(member_io_op::metadata_fua)];
        check(stats.calls > 0 && stats.failures == 0 && stats.bytes > 0, "journal FUA reaches each metadata view");
        calls += stats.calls;
    }
    check(calls == ring, "journal FUA per-member samples agree with engine ring paths");
}
} // namespace

void io_uring_tests()
{
    failed_ring_write_sticks();
    uring_file_queue();
    uring_band_order();
    uring_member_short_read();
    uring_journal_writes();
}
} // namespace tau::shora::test
