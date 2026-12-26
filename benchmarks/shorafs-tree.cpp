// Format 2/3 comparison on the same simulated mirror. Each row measures a
// fresh open after a checkpoint or synced tail. Count array assembly separately.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/fixtures.hpp"

#include <chrono>

#include <malloc.h>

using namespace tau::shora;

namespace
{
using timer = std::chrono::steady_clock;

std::int64_t heap_bytes()
{
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    const auto info = mallinfo2();
    return static_cast<std::int64_t>(info.uordblks + info.hblkhd);
#else
    return 0;
#endif
}

std::int64_t resident_kib()
{
    std::ifstream input("/proc/self/smaps_rollup");
    std::string key;
    while (input >> key)
    {
        if (key == "Rss:")
        {
            std::int64_t value = 0;
            input >> value;
            return value;
        }
        std::getline(input, key);
    }
    return 0;
}

void sample(bool sparse, unsigned count, unsigned format, bool tail = false)
{
    constexpr std::uint64_t page = 4096;
    constexpr unsigned probes = 128;
    const auto stride = sparse ? (std::uint64_t{1} << 40) : 1_MiB;
    const auto length = sparse ? page : 1_MiB;
    auto tag = [](unsigned i) { return static_cast<std::uint8_t>(i % 251 + 1); };
    test::native_rig rig({raid_layout::mirror, 2}, page);
    for (auto& disk : rig.media)
    {
        disk = std::make_shared<zoned_media_image>(disk->data->identity, physical_geometry{page, 2048, 2048, 0, 0}, 8);
    }
    rig.restart();
    {
        stripe_array array(rig.metadata.create(), rig.devices, 6, 64_KiB);
        array.create_volume("bench", 6);
        shora_fs fs(array, "bench", shora_fs::mode::format, 384, format);
        const auto ino = fs.create("file").ino;
        for (unsigned i = 0; i < count; ++i)
        {
            fs.write(ino, i * stride, byte_buffer(length, tag(i)));
        }
        fs.sync();
        array.checkpoint();
        if (tail)
        {
            fs.write(ino, (count - 1) * stride + length - page, byte_buffer(page, 255));
            fs.sync();
        }
    }
    rig.restart();
    const auto model = std::make_shared<timing_model>(2);
    for (unsigned i = 0; i < 2; ++i)
    {
        auto member = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = member.data;
    }
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    const auto assembled = model->totals();
    const auto rss = resident_kib();
    const auto heap = heap_bytes();
    const auto start = timer::now();
    shora_fs fs(array, "bench", shora_fs::mode::mount);
    const auto opened = timer::now();
    const auto heap_delta = heap_bytes() - heap;
    const auto rss_delta = resident_kib() - rss;
    const auto mounted = model->totals();
    const auto file = require_value(fs.lookup("file"), errc::corrupt, "missing recovered file");
    const auto before = fs.tree_stats();
    require(
        file.size == (count - 1) * stride + length && file.allocated == count * length,
        errc::corrupt,
        "invalid recovered length"
    );
    fs.configure_cache(0, false);
    const auto begin = timer::now();
    for (unsigned i = 0; i < probes; ++i)
    {
        const auto part = (i * 73 + 3) % count;
        const std::uint64_t offset = part * stride + (sparse ? 0 : (i * 89 % 256) * page);
        require(
            fs.read(file.ino, offset, page) == byte_buffer(page, tail && offset + page == file.size ? 255 : tag(part)),
            errc::corrupt,
            "wrong recovered payload"
        );
    }
    const auto finish = timer::now();
    const auto read = model->totals() - mounted;
    const auto after = fs.tree_stats();
    require(
        fs.read(file.ino, file.size - page, page) == byte_buffer(page, tail ? 255 : tag(count - 1)),
        errc::corrupt,
        "recovered stale tail"
    );
    std::cout << format << ',' << (tail ? "synced_tail" : "checkpoint") << ',' << (sparse ? "sparse" : "dense") << ','
              << file.size << ',' << file.allocated << ',' << fs.extent_count(file.ino) << ',' << assembled.read_bytes
              << ',' << (mounted - assembled).read_bytes << ','
              << std::chrono::duration_cast<std::chrono::microseconds>(opened - start).count() << ',' << heap_delta
              << ',' << rss_delta << ',' << before.overlap_bitmap_bytes << ',' << before.max_height << ','
              << before.nodes_read << ',' << before.proofs_read << ',' << probes << ',' << read.read_bytes << ','
              << after.nodes_read - before.nodes_read << ',' << after.proofs_read - before.proofs_read << ','
              << std::chrono::duration_cast<std::chrono::microseconds>(finish - begin).count() << '\n';
}
} // namespace

int main()
{
    std::cout
        << "format,recovery,kind,logical_bytes,allocated_bytes,extents,assemble_read_bytes,mount_read_bytes,mount_us,"
           "heap_delta_bytes,rss_delta_kib,bitmap_bytes,height,mount_node_reads,mount_proof_reads,probes,"
           "probe_read_bytes,probe_node_reads,probe_proof_reads,probe_us\n";
    for (auto version : {2U, 3U})
    {
        sample(false, 8, version);
        sample(false, 32, version);
        sample(true, 128, version);
        sample(true, 1024, version);
        sample(true, 4096, version);
        sample(false, 32, version, true);
        sample(true, 1024, version, true);
    }
}
