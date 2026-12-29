#include "../../apps/lab/random_writeback.hpp"
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <chrono>

#ifdef TAU_SHORA_TEST_UBLK_LAB
#include "../../apps/lab/block_backend.hpp"
#endif

namespace tau::shora::test
{
#ifdef TAU_SHORA_TEST_UBLK_LAB
// Two old segments each retain a live range. Opening the spare allows
// foreground writes again but does not discharge the rest of the victim.
static void check_gc_progress(bool buffered)
{
    native_rig rig({raid_layout::raid10, 4}, 4096, 6);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 256, 256, 0, 0}, 6);
    }
    rig.restart();
    {
        block_volume block(block_array(rig, true), "block", 256, true);
        for (unsigned i = 0; i < 48; ++i)
        {
            const auto lba = i < 8 ? i * 32 : i / 16 * 32;
            block.write(lba, byte_buffer(128_KiB, i + 1));
        }
        block.flush();
    }
    rig.restart();
    temp_directory directory;
    auto fd = ::open((directory.path / "queue").c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    check(fd >= 0, "temporary queue");
    {
        lab::block_export_backend backend("block", block_array(rig));
        cache_rig cache(16);
        if (buffered)
        {
            backend.set_cache(cache.cache, true);
        }
        byte_buffer page(4096, 99);
        check(lab::copy_to_request(fd, page.data(), page.size(), lab::ublk_position(0)) == 4096, "page");
        ublksrv_io_desc io{};
        io.op_flags = UBLK_IO_OP_WRITE;
        io.nr_sectors = 8;
        std::uint64_t append = 0;
        auto result = backend.process(fd, 0, io, append);
        if (!buffered)
        {
            check(result == lab::export_backend::deferred && backend.poll(), "first GC quantum");
            result = backend.process(fd, 0, io, append);
        }
        check(result == 4096, "resume foreground before reclamation");
        backend.finish();
        unsigned turns = 0;
        while (backend.poll())
        {
            check(++turns <= 6, "finish the same victim without starting another");
        }
        check(turns >= 2 && !backend.failed(), "bounded progress continues without a new deferral");
        backend.close();
    }
    ::close(fd);
    rig.restart();
    block_volume reopened(block_array(rig), "block");
    check(
        reopened.read(0, 1) == byte_buffer(4096, 99) && reopened.read(32, 32) == byte_buffer(128_KiB, 32),
        "foreground and relocated records survive a reopen"
    );
}

// Exercise actual barrier dispatch with a sparse file for the ublk user-copy window.
static void check_writeback_export(native_rig& rig, const byte_buffer& page)
{
    temp_directory directory;
    const auto path = (directory.path / "cache").string();
    record_cache::create_empty(file_device::create(path, record_cache::media_size(1)), 1);
    {
        auto file = std::make_shared<lab::direct_cache_file>(path);
        auto cache = record_cache::open(file);
        record_cache::cache_key key{"owner", "attachment", 8, 1, crc32c(page)};
        check(!file->touched() && !cache->get(key), "empty direct cache");
        cache->put(key, page);
        check(cache->get(key) == page && file->touched() == 1, "direct cache round trip");
        ++key.version;
        cache->put(key, page);
        check(
            cache->get(key) == page && file->touched() == 1 && cache->stats().writes == 2,
            "replacement reuses a slot"
        );
        rejects([&] { file->write(0, page); });
        rejects([&] { file->read(file->size(), 4096); });
        rejects([&] { file->read(1, 4096); });
    }
    auto fd = ::open((directory.path / "queue").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    check(fd >= 0, "fake ublk window");
    {
        cache_rig cache(128);
        lab::block_export_backend backend("block", block_array(rig));
        backend.set_cache(cache.cache, true);
        auto request = [&](unsigned op, unsigned lba)
        {
            ublksrv_io_desc io{};
            io.op_flags = op;
            io.start_sector = lba * 8ULL;
            io.nr_sectors = op == UBLK_IO_OP_FLUSH ? 0 : 8;
            std::uint64_t append = 0;
            return backend.process(fd, 0, io, append);
        };
        auto stage = [&](unsigned lba)
        {
            check(lab::copy_to_request(fd, page.data(), page.size(), lab::ublk_position(0)) == 4096, "payload");
            check(request(UBLK_IO_OP_WRITE, lba) == 4096 && backend.buffered(), "volatile completion");
        };
        stage(36);
        check(backend.batch(fd, std::array{0U, 1U}, nullptr).empty(), "no overtaking a buffered write");
        byte_buffer out(4096);
        check(lab::copy_to_request(fd, out.data(), out.size(), lab::ublk_position(0)) == 4096, "clear window");
        check(request(UBLK_IO_OP_READ, 36) == 4096 && !backend.buffered(), "read drains");
        check(::pread(fd, out.data(), out.size(), lab::ublk_position(0)) == 4096 && out == page, "read own write");
        stage(37);
        check(request(UBLK_IO_OP_DISCARD, 37) == 4096 && !backend.buffered(), "discard drains");
        stage(38);
        check(request(UBLK_IO_OP_FLUSH, 0) == 0 && !backend.buffered(), "flush drains");
        stage(39);
        check(request(UBLK_IO_OP_WRITE | UBLK_IO_F_FUA, 40) == 4096 && !backend.buffered(), "FUA drains");
        native_rig crash(rig);
        block_volume durable(block_array(crash), "block");
        check(
            durable.read(37, 1) == byte_buffer(4096) && durable.read(38, 3) == byte_buffer(12288, page.front()),
            "discard, flush and FUA survive power loss without cache"
        );
        stage(41);
        backend.finish();
        backend.close();
    }
    ::close(fd);
    rig.restart();
    block_volume closed(block_array(rig), "block");
    check(closed.read(41, 1) == page, "clean close drains");
}
#endif

void random_cache_raid10()
{
    using namespace std::chrono_literals;
    native_rig rig({raid_layout::raid10, 4}, 4096, 6);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 256, 256, 0, 0}, 6);
    }
    rig.restart();
    const byte_buffer page(4096, 61);
    const byte_buffer replacement(4096, 91);
    const byte_buffer scan(128_KiB, 22);
    {
        cache_rig cache(128);
        block_volume block(block_array(rig, true), "block", 256, true);
        block.set_cache(cache.cache, block_volume::cache_admission::random);
        block.write(0, scan);
        check(block.read(0, 32) == scan, "a large transfer bypasses cache");
        const auto empty = cache.cache->stats();
        check(!empty.hits && !empty.misses && !empty.writes, "large reads do not probe or fill the cache");
        block.write(80, page);
        block.write(81, page);
        check(cache.cache->stats().writes == 1, "the next sequential page bypasses cache");
        check(block.read(80, 1) == page && block.read(81, 1) == page, "small sequential reads");
        const auto small = cache.cache->stats();
        check(small.hits == 1 && !small.misses && small.writes == 1, "only the isolated read probes the cache");
        block.write(80, scan);
        check(block.read(80, 1) == byte_buffer(4096, 22), "a bypassed overwrite invalidates the old key");
        if constexpr (per_request_durability)
        {
            rejects([&] { lab::random_writeback buffer(block); });
            return;
        }

        lab::random_writeback buffer(block);
        const auto start = std::chrono::steady_clock::now();
        rejects([&] { buffer.stage(block.blocks(), page, start); });
        rejects([&] { buffer.stage(8, scan, start); });
        check(!buffer.pending(), "invalid writes cannot enter the buffer");
        buffer.stage(7, page, start);
        buffer.stage(15, page, start);
        buffer.poll(start + 1ms);
        check(buffer.pending(), "small writes share the same batch");
        buffer.poll(start + 2ms);
        check(buffer.stats().timed == 1 && buffer.stats().staged == 2, "count timer driven drains");
        check(!buffer.pending() && block.read(7, 1) == page && block.read(15, 1) == page, "timer appends before FLUSH");
        const auto writes = cache.cache->stats().writes;
        for (std::uint64_t i = 0; i < 32; ++i)
        {
            buffer.stage(128 + 2 * i, page, start);
        }
        check(
            !buffer.pending() && cache.cache->stats().writes == writes + 32,
            "full batch keeps scattered records eligible for cache"
        );
        for (std::uint64_t i = 0; i < 32; ++i)
        {
            buffer.stage(192 + i, page, start);
        }
        check(cache.cache->stats().writes == writes + 32, "a joined large sequential write bypasses cache");
        check(buffer.stats().full == 2 && buffer.stats().drains == 3, "count full and timed drains separately");
        buffer.stage(128, page, start);
        buffer.stage(128, replacement, start);
        check(buffer.pending() && block.read(128, 1) == page, "a duplicate starts a new ordered batch");
        cache.media->online = false;
        buffer.drain();
        check(!cache.cache->stats().enabled, "cache loss during drain is optional");
        block.flush();
    }
    rig.restart();
    {
        native_rig copy(rig);
        block_volume block(block_array(copy), "block");
        lab::random_writeback buffer(block);
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 2048; ++i)
        {
            buffer.stage(i % 32, page, start);
        }
        buffer.drain();
        const auto stats = buffer.stats();
        check(stats.fallback && stats.gc_steps && stats.gc_reclaimed, "count GC inside a failed join fallback");
        check(block.read(128, 1) == replacement && block.read(31, 1) == page, "GC preserves old and new records");
    }
#ifdef TAU_SHORA_TEST_UBLK_LAB
    check_writeback_export(rig, page);
    check_gc_progress(false);
    check_gc_progress(true);
    rig.restart();
#endif
    {
        block_volume block(block_array(rig), "block");
        lab::random_writeback buffer(block);
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 8; ++i)
        {
            buffer.stage(48 + i, page, start);
        }
        rig.media.front()->data->online = false;
        rejects([&] { buffer.drain(); });
        rig.media.front()->data->online = true;
        check(buffer.failed(), "acknowledged write failure is sticky");
        rejects([&] { buffer.drain(); });
        rejects([&] { buffer.stage(72, page); });
    }
    rig.restart({0});
    block_volume reopened(block_array(rig), "block");
    check(
        reopened.read(128, 1) == replacement && reopened.read(190, 1) == page,
        "drained scattered records survive cache and member loss"
    );
    check(reopened.read(192, 32) == byte_buffer(128_KiB, 61), "bulk bypass survives HDD-only reassembly");
}
} // namespace tau::shora::test
