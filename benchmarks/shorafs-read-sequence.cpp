#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <iostream>
#include <numeric>
#include <random>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr std::size_t unit = 1_MiB, length = 256_MiB;

void label(byte_buffer& data, std::size_t i)
{
    for (unsigned j = 0; j < 16; ++j)
    {
        data[j * 64_KiB] = static_cast<std::uint8_t>(i + 17ULL * j);
    }
}

struct member
{
    std::uint64_t cursor = 0, calls = 0, gaps = 0, backwards = 0, bytes = 0, batch = 0;

    void record(std::uint64_t at, std::size_t n)
    {
        gaps += calls != 0 && cursor != at;
        backwards += calls != 0 && cursor > at;
        cursor = at + n;
        ++calls;
        batch += n;
        bytes += n;
    }
};

void read_pass(const v9_rig& image, const std::string& name, unsigned seed, std::size_t request = unit)
{
    std::array<member, 4> lanes{};
    v9_rig rig(image);
    for (std::size_t i = 0; i < 4; ++i)
    {
        auto counts = std::make_shared<native_io_counts>();
        counts->trace_read = [&lanes, i](std::uint64_t at, std::size_t n) { lanes[i].record(at, n); };
        rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], counts);
    }
    array_options opts;
    opts.index_cache_pages = 16384;
    opts.index_cache_id = "fs/data";
    opts.io = std::make_shared<io::engine>(io::backend::threads);
    auto a = rig.open(true, opts);
    shora_fs fs(*a, "data", shora_fs::mode::mount);
    fs.configure_cache(16_MiB, true);
    fs.enable_append_batching(true);
    const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
    lanes = {};
    const auto before = a->read_stats();
    std::mt19937 rng(seed);
    std::vector<std::size_t> order(length / request);
    std::iota(order.begin(), order.end(), 0);
    if (name == "reverse")
    {
        std::ranges::reverse(order);
    }
    else if (name == "swap" || name == "rare")
    {
        for (std::size_t i = 0; i < order.size(); i += name == "swap" ? 2 : 16)
        {
            std::swap(order[i], order[i + 1]);
        }
    }
    else if (name == "paired")
    {
        for (std::size_t i = 0; i < order.size(); ++i)
        {
            order[i] = i / 2 + i % 2 * (order.size() / 2);
        }
    }
    else if (name == "late")
    {
        for (std::size_t i = 0; i < order.size(); i += 16)
        {
            std::rotate(order.begin() + i, order.begin() + i + 1, order.begin() + i + 16);
        }
    }
    else if (name != "ordered")
    {
        const auto skew = name == "shuffle4" ? 4U : name == "shuffle16" ? 16U : order.size();
        for (std::size_t i = 0; i < order.size(); i += skew)
        {
            std::shuffle(order.begin() + i, order.begin() + i + skew, rng);
        }
    }
    byte_buffer expected(unit);
    std::uint64_t serial = 0;
    std::uint64_t all = 0;
    std::uint64_t none = 0;
    for (auto i : order)
    {
        const auto offset = i * request;
        label(expected, offset / unit);
        auto bytes = fs.read(ino, offset, request);
        fs.touch_access(ino);
        require(
            std::ranges::equal(bytes, std::span(expected).subspan(offset % unit, request)),
            errc::corrupt,
            "data mismatch"
        );
        const auto active = std::ranges::count_if(lanes, [](const auto& m) { return m.batch != 0; });
        all += active == 4;
        none += active == 0;
        serial += std::ranges::max(lanes, {}, &member::batch).batch;
        for (auto& m : lanes)
        {
            m.batch = 0;
        }
    }
    const auto now = a->read_stats();
    std::uint64_t gaps = 0;
    std::uint64_t backwards = 0;
    std::uint64_t calls = 0;
    for (const auto& m : lanes)
    {
        calls += m.calls;
        gaps += m.gaps;
        backwards += m.backwards;
    }
    require(calls == now.member_reads - before.member_reads, errc::corrupt, "member trace mismatch");
    std::cout << name << ',' << seed << ',' << request / 1_KiB << ',' << length / 1_KiB << ','
              << now.member_reads - before.member_reads << ',' << now.prefetched - before.prefetched << ',' << gaps
              << ',' << backwards << ',' << all << ',' << none << ',' << serial / 1_KiB;
    for (const auto& m : lanes)
    {
        std::cout << ',' << m.bytes / 1_KiB;
    }
    std::cout << '\n' << std::flush;
}
} // namespace

int main()
{
    v9_rig rig({raid_layout::raid10, 4});
    {
        auto a = rig.create(130);
        a->create_volume("data", 130);
        shora_fs fs(*a, "data", shora_fs::mode::format, 393216, 3);
        fs.enable_append_batching(true);
        const auto ino = fs.create("large").ino;
        byte_buffer data(unit);
        for (std::size_t i = 0; i < length / unit; ++i)
        {
            label(data, i);
            fs.write(ino, i * unit, data);
        }
        fs.sync();
        a->close();
    }
    std::cout << "order,seed,request_kib,length_kib,commands,prefetched,gaps,backwards,all,none,busy_kib,m0_kib,m1_kib,"
                 "m2_kib,m3_kib\n";
    for (const auto* name : {"ordered", "paired", "rare", "late", "swap", "shuffle4", "shuffle16", "reverse", "random"})
    {
        read_pass(rig, name, 47011);
    }
    read_pass(rig, "shuffle4", 47011, 128_KiB);
    for (unsigned seed = 47012; seed <= 47020; ++seed)
    {
        read_pass(rig, "shuffle4", seed);
        read_pass(rig, "shuffle16", seed);
        read_pass(rig, "random", seed);
    }
}
