// The raw io_uring queue on a regular file (RFC 0023 S1-10; acceptance: at least 2 GiB/s at QD32 on tmpfs).
//
//   shora_uring_raw [DIRECTORY] [MIB] [REQUEST_KIB] [DEPTH]
//
// Creates a file device in DIRECTORY (default /dev/shm), writes MIB MiB (default 2048) through one queue
// in REQUEST_KIB requests (default 128) with DEPTH of them in flight (default 32), flushes, reads it all
// back the same way, checks a tag in every request and prints each phase's throughput.
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/io/engine.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

using namespace tau::shora;

namespace
{
struct run_state
{
    std::size_t completed = 0;
    std::size_t failed = 0;
    std::size_t mismatches = 0;
    std::vector<io::request*> idle;

    static void done(io::request& r) noexcept
    {
        auto& s = *static_cast<run_state*>(r.context);
        ++s.completed;
        s.failed += r.result ? 0 : 1;
        if (r.op == io::opcode::read)
        {
            std::uint64_t tag = 0;
            std::memcpy(&tag, r.data.data(), sizeof tag);
            s.mismatches += tag != r.offset ? 1 : 0;
        }
        s.idle.push_back(&r);
    }
};

// Moves `total` bytes in `requests`, keeping all of them in flight; returns the seconds taken.
double phase(
    io::queue& q,
    std::vector<io::request>& requests,
    io::opcode op,
    std::uint64_t total,
    std::size_t& mismatches
)
{
    run_state state;
    const auto size = requests.front().data.size();
    const auto count = total / size;
    for (auto& r : requests)
    {
        r.op = op;
        r.done = &run_state::done;
        r.context = &state;
        state.idle.push_back(&r);
    }
    std::uint64_t next = 0;
    const auto begin = std::chrono::steady_clock::now();
    while (state.completed < count)
    {
        while (!state.idle.empty() && next < count)
        {
            io::request& r = *state.idle.back();
            state.idle.pop_back();
            r.offset = next * size;
            if (op == io::opcode::write)
            {
                std::memcpy(r.data.data(), &r.offset, sizeof r.offset);
            }
            q.submit(r);
            ++next;
        }
        q.reap(true);
    }
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - begin;
    require(state.failed == 0, errc::io, "a benchmark request failed");
    mismatches += state.mismatches;
    return elapsed.count();
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::filesystem::path directory = argc > 1 ? argv[1] : "/dev/shm";
        const std::uint64_t mib = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 2048;
        const std::size_t request_kib = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 128;
        const auto depth = static_cast<std::uint32_t>(argc > 4 ? std::strtoul(argv[4], nullptr, 10) : 32);
        require(
            mib > 0 && request_kib > 0 && depth > 0 && mib * 1024 % request_kib == 0,
            errc::invalid,
            "bad arguments"
        );
        if (!io::uring_available())
        {
            std::puts("io_uring backend unavailable (build with --uring=y on a kernel that allows io_uring)");
            return 2;
        }
        const auto total = mib * 1_MiB;
        const auto path = directory / ("taushora-uring-raw-" + std::to_string(::getpid()));
        std::vector<byte_buffer> buffers(depth, byte_buffer(request_kib * 1024, 0x5a));
        std::size_t mismatches = 0;
        double write_seconds = 0;
        double flush_seconds = 0;
        double read_seconds = 0;
        {
            auto device = file_device::create(path.string(), total);
            io::engine engine(io::backend::uring, 0, depth);
            auto& q = engine.queue_for(device);
            require(q.depth() == depth, errc::unsupported, "the device did not get an io_uring queue");
            std::vector<io::request> requests(depth);
            for (std::size_t i = 0; i < depth; ++i)
            {
                requests[i].data = buffers[i];
            }
            write_seconds = phase(q, requests, io::opcode::write, total, mismatches);
            const auto flush_begin = std::chrono::steady_clock::now();
            io::batch flush(engine);
            flush.add(q, io::opcode::flush);
            flush.run();
            flush_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - flush_begin).count();
            read_seconds = phase(q, requests, io::opcode::read, total, mismatches);
        }
        std::filesystem::remove(path);
        const double gib = static_cast<double>(total) / static_cast<double>(1_GiB);
        std::printf(
            "uring raw %s: %llu MiB in %zu KiB requests at QD%u: write %.2f GiB/s, flush %.3f s, read %.2f GiB/s\n",
            directory.c_str(),
            static_cast<unsigned long long>(mib),
            request_kib,
            depth,
            gib / write_seconds,
            flush_seconds,
            gib / read_seconds
        );
        require(mismatches == 0, errc::corrupt, "read back a request tag that differs from its offset");
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
