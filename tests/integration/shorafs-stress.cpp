// stdin and stdout are the dispatch reply and request pipes after INIT
// and lookup. All senders share the same inode, handle and depth budget.
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <linux/fuse.h>
#include <unistd.h>

namespace
{
using clock_type = std::chrono::steady_clock;
constexpr unsigned page = 4096;
constexpr unsigned first = 1000000;

void check(bool ok)
{
    if (!ok)
    {
        std::fputs("bad stress packet or arguments\n", stderr);
        std::abort();
    }
}

struct write_request
{
    fuse_in_header header{};
    fuse_write_in write{};
    std::array<unsigned char, page> data{};
};

struct read_request
{
    fuse_in_header header{};
    fuse_read_in read{};
};

struct barrier_request
{
    fuse_in_header header{};
    fuse_fsync_in sync{};
};

struct test
{
    const unsigned ino, depth, senders, count, sync, pages;
    const bool mixed;
    std::atomic<unsigned> issued{0};
    std::mutex input, output;
    std::vector<unsigned char> received;
    std::vector<std::atomic<clock_type::time_point>> start;
    std::vector<long> latency;
    std::barrier<> ready;

    test(unsigned file, unsigned d, unsigned threads, unsigned n, unsigned durable, bool reads, unsigned span)
        : ino(file)
        , depth(d)
        , senders(threads)
        , count(n)
        , sync(durable)
        , pages(span)
        , mixed(reads)
        , received(n)
        , start(n)
        , latency(n)
        , ready(threads + 1)
    {
    }

    void send(const auto& request)
    {
        // WRITE is larger than PIPE_BUF. Serialize complete records.
        std::unique_lock lock(output, std::defer_lock);
        if (senders > 1)
        {
            lock.lock();
        }
        check(::write(STDOUT_FILENO, &request, sizeof(request)) == sizeof(request));
    }

    void run()
    {
        write_request packet;
        auto& header = packet.header;
        header.len = sizeof(packet);
        header.nodeid = ino;
        header.opcode = FUSE_WRITE;
        header.pid = ::getpid();
        header.uid = ::getuid();
        header.gid = ::getgid();
        packet.write.size = page;
        packet.write.flags = O_RDWR | O_DIRECT;
        barrier_request barrier;
        barrier.header = header;
        barrier.header.len = sizeof(barrier);
        barrier.header.opcode = FUSE_FSYNC;
        barrier.sync.fsync_flags = 1;
        read_request cold;
        cold.header = header;
        cold.header.len = sizeof(cold);
        cold.header.opcode = FUSE_READ;
        cold.read.size = page;
        cold.read.flags = O_RDONLY | O_DIRECT;
        const auto submit = [&]
        {
            const auto i = issued.fetch_add(1, std::memory_order_relaxed);
            if (i < count)
            {
                const auto position = (i * 997U) % pages;
                header.unique = first + i;
                packet.write.offset = (position + 64ULL) * page;
                packet.data.fill(1 + position % 251);
                start[i] = clock_type::now();
                send(packet);
            }
        };
        ready.arrive_and_wait();
        for (unsigned i = 0; i < depth / senders; ++i)
        {
            submit();
        }
        // Any sender can take the next reply. Refill its slot only
        // after the matching data barrier, even on out-of-order returns.
        for (unsigned done = 0; done < count / senders;)
        {
            fuse_out_header reply{};
            {
                std::unique_lock lock(input, std::defer_lock);
                if (senders > 1)
                {
                    lock.lock();
                }
                check(::read(STDIN_FILENO, &reply, sizeof(reply)) == sizeof(reply) && !reply.error);
                check(reply.unique >= first && reply.unique < first + 3ULL * count);
                const auto id = reply.unique - first;
                if (id < count)
                {
                    fuse_write_out result{};
                    check(
                        reply.len == sizeof(reply) + sizeof(result)
                        && ::read(STDIN_FILENO, &result, sizeof(result)) == sizeof(result) && result.size == page
                    );
                    check(!received[id]);
                    received[id] = 1;
                }
                else if (id < 2ULL * count)
                {
                    check(sync && reply.len == sizeof(reply) && received[id - count] == 1);
                    received[id - count] = 2;
                }
                else
                {
                    const auto pos = id - 2ULL * count;
                    check(mixed && pos % 128 == 0 && received[pos] == 1 + sync);
                    std::array<unsigned char, page> data{};
                    check(reply.len == sizeof(reply) + page);
                    for (unsigned offset = 0; offset < page;)
                    {
                        const auto n = ::read(STDIN_FILENO, data.data() + offset, page - offset);
                        check(n > 0);
                        offset += static_cast<unsigned>(n);
                    }
                    check(std::ranges::all_of(data, [](auto byte) { return byte == 0; }));
                    ++received[pos];
                }
            }
            const auto id = reply.unique - first;
            if (sync && id < count)
            {
                barrier.header.unique = reply.unique + count;
                send(barrier);
                continue;
            }
            const auto pos = id % count;
            if (mixed && id < 2ULL * count && pos % 128 == 0)
            {
                // Keep the same depth. Every 128th slot has to wait
                // for a slow native shard before submitting another write.
                cold.header.unique = first + 2ULL * count + pos;
                cold.read.offset = (64 + pages + (pos / 128 % 16) * 16) * page;
                send(cold);
                continue;
            }
            latency[pos] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now() - start[pos].load()).count();
            ++done;
            submit();
        }
    }

    void measure()
    {
        std::vector<std::jthread> pool;
        pool.reserve(senders);
        for (unsigned i = 0; i < senders; ++i)
        {
            pool.emplace_back([this] { run(); });
        }
        const auto begin = clock_type::now();
        ready.arrive_and_wait();
        pool.clear();
        const auto seconds = std::chrono::duration<double>(clock_type::now() - begin).count();
        for (unsigned i = 0; i < count; ++i)
        {
            check(received[i] == 1 + sync + (mixed && i % 128 == 0));
        }
        std::ranges::sort(latency);
        std::fprintf(
            stderr,
            "%.0f %.2f %.2f\n",
            count / seconds,
            static_cast<double>(latency[count / 2]) / 1000.,
            static_cast<double>(latency[count * 99 / 100]) / 1000.
        );
    }
};
} // namespace

int main(int argc, char** argv)
{
    check(argc == 7 || argc == 8);
    auto number = [&](unsigned i) { return static_cast<unsigned>(std::strtoul(argv[i], nullptr, 10)); };
    test trial(number(1), number(2), number(3), number(4), number(5), number(6) != 0, argc == 8 ? number(7) : 2048);
    check(
        trial.pages && trial.sync <= 1 && trial.senders && trial.depth <= 32 && trial.depth >= trial.senders
        && trial.depth % trial.senders == 0 && trial.count >= trial.depth && trial.count % trial.senders == 0
    );
    trial.measure();
}
