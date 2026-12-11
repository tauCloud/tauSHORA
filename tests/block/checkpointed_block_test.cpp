#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void native_stripe_verify_on_read()
{
    constexpr unsigned stripe = 4096;
    for (bool shared : {false, true})
    {
        native_rig rig({raid_layout::stripe, 4});
        auto counts = std::make_shared<native_io_counts>();
        counts->shared_flush = shared;
        counts->subrange_reads = true;
        for (std::size_t i = 0; i < rig.devices.size(); ++i)
        {
            auto disk = rig.devices[i];
            rig.devices[i] = std::make_shared<counted_zoned_device>(disk, counts);
            if (shared)
            {
                rig.metadata.devices[i] = std::make_shared<shared_flush_metadata>(rig.metadata.devices[i], disk);
            }
        }
        byte_buffer first(stripe, 17);
        byte_buffer second(stripe, 91);
        {
            stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
            array.create_volume("data", 1);
            auto lease = array.acquire_volume("data");
            lab::native_write_buffer cache(array, "data", lease, stripe_verification::on_read);
            counts->read = 0;
            cache.write(0, first, false, false);
            cache.flush(); // the admitting write completes before it is durable (RFC 0023 2.2)
            cache.write(8, second, false, false);
            {
                native_rig crash(rig);
                stripe_array recovered(checkpoint_store::assemble(crash.metadata.devices), crash.devices);
                check(
                    recovered.report_volume("data")[0].wp == 8 && recovered.read_volume("data", 0, 8) == first,
                    "drive-barrier mode recovers the certified prefix before FUA"
                );
            }
            rejects(
                [&]
                {
                    cache.write_from(
                        16,
                        first.size(),
                        false,
                        false,
                        [](auto dest)
                        {
                            dest.front() = 255;
                            throw error(errc::io, "injected short ublk copy");
                        }
                    );
                }
            );
            cache.write(16, first, false, true);
            check(counts->read == 0, "complete RAID0 stripe data skips immediate readback on both flush-domain paths");
            cache.flush();
            check(array.read_volume("data", 8, 8) == second, "drive-barrier reads validate written data");
            auto read = array.prepare_stripe_read("data", 9, 1);
            check(
                read && read() == byte_buffer(512, 91),
                "prepared small RAID0 read checks and slices its physical shard"
            );
            counts->bad_shard = true;
            rejects([&] { (void)read(); });
            counts->bad_shard = false;
            cache.write(24, second, false, false);
            rig.media[1]->data->online = false;
            rejects([&] { cache.flush(); });
            rejects([&] { cache.flush(); });
            rig.media[1]->data->online = true;
        }
        rig.restart();
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        check(
            array.report_volume("data")[0].wp == 24 && array.read_volume("data", 16, 8) == first,
            "failure after FUA fences writes and preserves the durable checkpoint"
        );
        auto& disk = *rig.media[0];
        auto used = std::find_if(disk.zones.begin(), disk.zones.end(), [](const auto& z) { return z.wp != 0; });
        require(used != disk.zones.end(), errc::corrupt, "missing test band");
        disk.data->bytes[(used - disk.zones.begin()) * disk.geometry.zone_blocks * disk.geometry.block_size] ^= 1;
        rejects([&] { array.read_volume("data", 0, 8); });
        rejects([&] { array.scrub(); });
    }
}

void fragment_and_writeback_tests()
{
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5})
    {
        native_rig rig({layout, 4});
        std::vector<std::shared_ptr<native_io_counts>> counts;
        for (auto& member : rig.devices)
        {
            auto io = std::make_shared<native_io_counts>();
            io->subrange_reads = true;
            member = std::make_shared<counted_zoned_device>(member, io);
            counts.push_back(io);
        }
        {
            stripe_array array(rig.metadata.create(), rig.devices, 2, 2048);
            array.create_volume("data", 1);
            auto lease = array.acquire_volume("data");
            lab::native_write_buffer buffer(array, "data", lease);
            byte_buffer payload(array.stripe_bytes() * 2, 91);
            buffer.write(0, payload, false, true);
            array.enable_fragment_cache();
            for (auto& io : counts)
            {
                io->read = 0;
            }
            for (std::uint64_t sector : {0, 2, 1, 3})
            {
                auto read = array.prepare_stripe_read("data", sector, 1);
                check(read && read() == byte_buffer(512, 91), "fragment read returns its checked slice");
            }
            check(counts[0]->read == 2048, "four disjoint slices require one member read");
            if (layout == raid_layout::raid10)
            {
                auto lba = array.stripe_bytes() / 512;
                check(
                    array.read_volume("data", lba, 1) == byte_buffer(512, 91) && counts[2]->read == 2048,
                    "ordinary odd-stripe reads use the other mirror"
                );
                counts[3]->bad_shard = true;
                auto read = array.prepare_stripe_read("data", lba + 4, 1);
                check(
                    read && read() == byte_buffer(512, 91),
                    "failed prepared mirror read reconstructs from a healthy copy"
                );
                counts[3]->bad_shard = false;
            }
            array.manage_volume("data", 0, zone_op::reset, lease);
            buffer.write(0, byte_buffer(payload.size(), 53), false, true);
            check(
                array.read_volume("data", 0, 1) == byte_buffer(512, 53),
                "reset cannot reuse a cached old-generation shard"
            );
            counts[0]->bad_shard = true;
            rejects([&] { array.scrub(); });
            counts[0]->bad_shard = false;
        }
        rig.restart();
        stripe_array reopened(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        check(reopened.read_volume("data", 0, 1) == byte_buffer(512, 53), "protected buffered FUA survives reopen");
    }
    ublksrv_io_desc desc[5]{};
    const std::vector<unsigned> tags{0, 1, 2, 3, 4};
    for (auto& i : desc)
    {
        i.op_flags = UBLK_IO_OP_WRITE;
        i.nr_sectors = 256;
    }
    desc[0].start_sector = 512;
    desc[1].start_sector = 0;
    desc[2].start_sector = 256;
    desc[1].op_flags |= UBLK_IO_F_FUA;
    desc[3].op_flags = UBLK_IO_OP_FLUSH;
    check(
        lab::plan_block_writes(tags, desc, 32, 128, 32, false) == std::vector<std::size_t>{1, 2, 0},
        "out-of-order contiguous writeback tags share one root before a flush"
    );
    check(
        lab::plan_block_writes(tags, desc, 32, 128, 32, true) == std::vector<std::size_t>{0},
        "paired FUA waits for the realtime buffer separately"
    );
    desc[2].start_sector = 0;
    check(
        lab::plan_block_writes(tags, desc, 32, 128, 32, false) == std::vector<std::size_t>{0},
        "overlap cannot be reordered or admitted beyond the scatter reserve"
    );
}

void native_stripe_pipeline()
{
    using namespace std::chrono_literals;
    native_rig rig({raid_layout::stripe, 4});
    for (auto& disk : rig.media)
    {
        disk = std::make_shared<zoned_media_image>(disk->data->identity, physical_geometry{512, 2048, 2048, 0, 0}, 4);
    }
    for (auto& member : rig.metadata.media)
    {
        member = std::make_shared<media_image>(member->identity, checkpoint_store::media_size + 12_MiB);
    }
    rig.restart();
    auto counts = std::make_shared<native_io_counts>();
    for (auto& disk : rig.devices)
    {
        disk = std::make_shared<counted_zoned_device>(disk, counts);
    }
    byte_buffer first(65536, 7);
    byte_buffer large(1U << 20, 17);
    byte_buffer next(65536, 29);
    {
        // The lab buffer's own background batches need the write-through array it was built on: array
        // staging (S1-12b) completes them before any member write, and replaces the buffer next.
        array_options options;
        options.staging = false;
        stripe_array array(rig.metadata.create(), rig.devices, 2, 16384, false, options);
        array.create_volume("data", 2);
        auto lease = array.acquire_volume("data");
        lab::native_write_buffer cache(array, "data", lease, stripe_verification::on_read, 1U << 20);
        cache.write(0, first, false, true);
        std::promise<void> entered;
        std::promise<void> release;
        auto started = entered.get_future();
        auto gate = release.get_future();
        bool once = true;
        counts->before_write = [&]
        {
            if (std::exchange(once, false))
            {
                entered.set_value();
                require(gate.wait_for(8s) == std::future_status::ready, errc::io, "pipeline test gate expired");
            }
        };
        const auto at = first.size() / 512;
        const auto second = at + large.size() / 512;
        cache.write(at, large, false, false);
        check(started.wait_for(2s) == std::future_status::ready, "full ordinary batch starts a background write");
        auto append = std::async(std::launch::async, [&] { return cache.write(0, next, true, false); });
        const bool overlaps = append.wait_for(2s) == std::future_status::ready;
        auto fua =
            std::async(std::launch::async, [&] { return cache.write(second + next.size() / 512, first, false, true); });
        const bool waited = fua.wait_for(50ms) == std::future_status::timeout;
        release.set_value();
        check(
            overlaps && append.get() == second,
            "a subsequent zone append completes while the prior batch is blocked"
        );
        check(waited && fua.get() == second + next.size() / 512, "FUA waits for both ordered batches");
        cache.flush();
        counts->before_write = {};
        check(cache.stats().runs == 2, "both successful publications are accounted once");
        rig.media[0]->data->online = false;
        cache.write(second + (next.size() + first.size()) / 512, large, false, false);
        rejects([&] { cache.flush(); });
        rejects([&] { cache.flush(); });
        rig.media[0]->data->online = true;
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    const auto end = (first.size() * 2 + large.size() + next.size()) / 512;
    check(array.report_volume("data")[0].wp == end, "asynchronous member failure preserves the last FUA boundary");
    check(
        array.read_volume("data", first.size() / 512, large.size() / 512) == large
            && array.read_volume("data", (first.size() + large.size()) / 512, next.size() / 512) == next,
        "independent reopen preserves both overlapped batches"
    );
}

void native_stripe_large_run()
{
    native_rig rig({raid_layout::stripe, 4}, 512, 3);
    for (auto& media : rig.media)
    {
        media = std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 8192, 8192, 0, 0}, 3);
    }
    rig.restart();
    auto ops = std::make_shared<native_io_counts>();
    ops->shared_flush = true;
    for (std::size_t i = 0; i < rig.devices.size(); ++i)
    {
        auto disk = rig.devices[i];
        rig.devices[i] = std::make_shared<counted_zoned_device>(disk, ops);
        rig.metadata.devices[i] = std::make_shared<shared_flush_metadata>(rig.metadata.devices[i], disk);
    }
    constexpr std::size_t unit = 16384;
    constexpr std::size_t stripe = 4 * unit;
    byte_buffer run(140 * stripe + 512);
    for (std::size_t i = 0; i < run.size(); ++i)
    {
        run[i] = (i / 512 * 31 + i % 233) % 256;
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 2, unit);
        array.create_volume("data", 1);
        auto lease = array.acquire_volume("data");
        lab::native_write_buffer cache(array, "data", lease);
        cache.write(0, byte_buffer(stripe, 53), false, true);
        auto sequence = array.checkpoint_sequence();
        ops->largest = ops->read = ops->written = 0;
        for (std::size_t at = 0; at < run.size();)
        {
            const auto n = std::min<std::size_t>(1_MiB, run.size() - at);
            cache.write((stripe + at) / 512, std::span(run).subspan(at, n), false, false);
            at += n;
        }
        cache.flush();
        check(
            array.checkpoint_sequence() == sequence + 1,
            "140 sequential stripe checksums and the partial tail share one certificate"
        );
        check(
            ops->largest == 2_MiB && ops->written == 140 * stripe && ops->read == ops->written,
            "large member runs are split at the adapter limit and verified completely"
        );
        const auto stats = cache.stats();
        check(
            stats.runs == 1 && stats.bytes == run.size() && stats.largest == run.size(),
            "cache counters describe the complete published run"
        );
        const auto before = array.checksum_stats()->reads;
        for (std::size_t pos = 0; pos < run.size();)
        {
            const auto n = std::min(run.size() - pos, array.stripe_io_limit());
            auto observed = array.read_volume("data", (stripe + pos) / 512, n / 512);
            check(
                std::equal(observed.begin(), observed.end(), run.begin() + pos),
                "certified checksum pages cover a first sequential read"
            );
            pos += n;
        }
        check(
            array.checksum_stats()->reads == before,
            "a first sequential read does not seek back to newly certified CMR checksum pages"
        );
        cache.write((stripe + run.size()) / 512, byte_buffer(stripe, 77), false, false);
        ops->bad_shard = true;
        rejects([&] { cache.flush(); });
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    check(
        array.report_volume("data")[0].wp == (stripe + run.size()) / 512,
        "failed shared-barrier verification cannot advance the write pointer"
    );
    for (std::size_t at = 0; at < run.size();)
    {
        const auto n = std::min<std::size_t>(array.stripe_io_limit(), run.size() - at);
        auto data = array.read_volume("data", (stripe + at) / 512, n / 512);
        check(
            std::equal(data.begin(), data.end(), run.begin() + at),
            "reopen preserves every byte of the multi-leaf batch"
        );
        at += n;
    }
}

void joined_block_checkpoints()
{
    {
        native_rig rig({raid_layout::raid5, 4}, 512, 6);
        byte_buffer data(std::size_t{12} * 512);
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            data[i] = static_cast<std::uint8_t>(i / 512 + 31 * i);
        }
        {
            std::vector<std::shared_ptr<native_io_counts>> counts;
            for (auto& member : rig.devices)
            {
                auto io = std::make_shared<native_io_counts>();
                io->subrange_reads = true;
                member = std::make_shared<counted_zoned_device>(member, io);
                counts.push_back(io);
            }
            stripe_array array(rig.metadata.create(), rig.devices, 3, 512, true);
            array.create_volume("data", 1);
            array.write_volume("data", 0, data);
            array.flush(); // the media checks below read the durable image
            for (auto& io : counts)
            {
                io->read = 0;
            }
            for (unsigned lba = 0; lba < 12; ++lba)
            {
                check(
                    array.read_volume("data", lba, 1)
                        == byte_buffer(
                            data.begin() + static_cast<std::ptrdiff_t>(lba) * 512,
                            data.begin() + (static_cast<std::ptrdiff_t>(lba + 1)) * 512
                        ),
                    "volume subrange read selects its rotated data shard"
                );
            }
            for (const auto& io : counts)
            {
                check(io->read == std::size_t{3} * 512, "all four physical members serve healthy reads");
            }
            auto& zones = rig.media.front()->zones;
            auto band = std::find_if(zones.begin(), zones.end(), [](const auto& z) { return z.wp != 0; });
            check(band != zones.end(), "rotated write allocated a physical band");
            for (unsigned stripe = 0; stripe < 4; ++stripe)
            {
                auto shards = encode_shards(
                    rig.metadata.config,
                    std::span(data).subspan(static_cast<std::size_t>(stripe) * 1536, 1536)
                );
                auto offset = (band - zones.begin()) * 32 * 512 + static_cast<std::ptrdiff_t>(stripe) * 512;
                for (unsigned logical = 0; logical < 4; ++logical)
                {
                    const auto& disk = rig.media[(logical + stripe) % 4]->data->bytes;
                    check(
                        std::equal(shards[logical].begin(), shards[logical].end(), disk.begin() + offset),
                        "rotating each stripe distributes both parity and data across all four members"
                    );
                }
            }
            array.scrub();
            array.begin_maintenance(stripe_maintenance_kind::rebalance);
            finish_native_maintenance(array);
        }
        for (unsigned missing = 0; missing < 4; ++missing)
        {
            rig.restart({missing});
            auto array = block_array(rig);
            check(array->read(0, 12) == data, "rotated RAID5 recovers every member loss after remapping and reopen");
        }
        rig.restart();
        native_replacement_rig replacement(rig);
        replacement.base.restart({0});
        stripe_array array(checkpoint_store::assemble(replacement.base.metadata.devices), replacement.base.devices);
        array.begin_replacement(replacement.replacements);
        finish_native_rebuild(array);
        array.scrub();
        check(array.read(0, 12) == data, "replacement reconstructs the physical rotation before restoring redundancy");
    }
    {
        native_rig many({raid_layout::raid5, 4});
        for (auto& disk : many.media)
        {
            disk = std::make_shared<zoned_media_image>(disk->data->identity, physical_geometry{512, 4, 4, 2, 4}, 2048);
        }
        for (auto& member : many.metadata.media)
        {
            member = std::make_shared<media_image>(member->identity, checkpoint_store::media_size + 18_MiB);
        }
        many.restart();
        {
            stripe_array array(many.metadata.create(), many.devices, 5, 512);
            array.grow_pool(1);
            array.write(array.report_zones().at(5).start, byte_buffer(512, 67));
            array.write(0, byte_buffer(std::size_t{3} * 512, 71));
            array.close();
        }
        many.restart({2});
        auto array = block_array(many);
        check(
            array->read(array->report_zones().at(5).start, 1) == byte_buffer(512, 67)
                && array->read(0, 3) == byte_buffer(std::size_t{3} * 512, 71),
            "compact tail reservation supports growth, sealed data and degraded reopen in 10 MiB of CMR"
        );
    }
    {
        native_rig rig({raid_layout::raid5, 4});
        auto io = std::make_shared<native_io_counts>();
        for (auto& dev : rig.devices)
        {
            dev = std::make_shared<counted_zoned_device>(dev, io);
        }
        stripe_array array(rig.metadata.create(), rig.devices, 3, 1024);
        byte_buffer data(4 * 3_KiB);
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            data[i] = (i / 512) * 9;
        }
        array.write(0, data);
        array.flush(); // staged until a FLUSH writes the batch (S1-12b)
        check(
            io->largest == 4096 && io->written == std::size_t{4} * 4096,
            "four full stripes append as one contiguous write per member"
        );
        array.flush(); // the corruption below edits the durable image
        io->read = 0;
        check(
            array.read(1, 2) == byte_buffer(data.begin() + 512, data.begin() + 1536) && io->read == 2048,
            "a read straddling two data shards verifies both"
        );
        auto active = std::find_if(
            rig.media[0]->zones.begin(),
            rig.media[0]->zones.end(),
            [](const auto& zone) { return zone.wp != 0; }
        );
        check(active != rig.media[0]->zones.end(), "sealed stripes have a physical band");
        auto offset = (active - rig.media[0]->zones.begin()) * 32 * 512;
        rig.media[0]->data->bytes[offset + 513] ^= 1;
        check(
            array.read(1, 1) == byte_buffer(data.begin() + 512, data.begin() + 1024),
            "corrupt requested data shard reconstructs from parity"
        );
        rejects([&] { array.scrub(); });
        rig.media[1]->data->bytes[offset + 513] ^= 1;
        rejects([&] { array.read(1, 1); });
    }
    native_rig rig({raid_layout::raid5, 4}, 4096, 6);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 256, 256, 128, 0}, 6);
    }
    for (auto& m : rig.metadata.media)
    {
        m = std::make_shared<media_image>(m->identity, checkpoint_store::media_size + 16_MiB);
    }
    rig.restart();
    {
        native_rig large(rig);
        byte_buffer batch(static_cast<std::size_t>(block_volume::max_joined_blocks) * 4096);
        for (std::size_t i = 0; i < batch.size(); ++i)
        {
            batch[i] = i / 4096;
        }
        {
            auto array = std::make_shared<stripe_array>(large.metadata.create(), large.devices, 5, 65536);
            array->create_volume("block", 5);
            block_volume block(array, "block", 256);
            block.write(
                0,
                byte_buffer(std::size_t{32} * 4096)
            ); // Admit the segment before timing the joined publication.
            // A translated write completes without a commit; the FLUSH is one transaction (S1-8b).
            auto seq = array->checkpoint_sequence();
            check(
                block.try_join_write(63, batch) && array->checkpoint_sequence() == seq,
                "a joined translated write completes without a commit"
            );
            block.flush();
            check(
                array->checkpoint_sequence() == seq + 1,
                "512 KiB misaligned sequential RAID5 writes share one durable root"
            );
            check(
                !block.try_join_write(0, byte_buffer(batch.size() + 4096)),
                "oversize translations fall back without mutation"
            );
        }
        large.restart({1});
        block_volume recovered(block_array(large), "block");
        for (unsigned i = 0; i < block_volume::max_joined_blocks; i += 32)
        {
            check(
                recovered.read(63 + i, 32)
                    == byte_buffer(
                        batch.begin() + static_cast<std::ptrdiff_t>(i) * 4096,
                        batch.begin() + (static_cast<std::ptrdiff_t>(i + 32)) * 4096
                    ),
                "joined data and map recover across leaf boundaries with one RAID5 member missing"
            );
        }
    }
    {
        native_rig packed(rig);
        for (auto& m : packed.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 512, 512, 128, 0}, 6);
        }
        packed.restart();
        auto counters = std::make_shared<native_io_counts>();
        counters->subrange_reads = true;
        for (auto& member : packed.devices)
        {
            member = std::make_shared<counted_zoned_device>(member, counters);
        }
        byte_buffer data(std::size_t{240} * 4096);
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            data[i] = i / 4096;
        }
        {
            auto array = std::make_shared<stripe_array>(packed.metadata.create(), packed.devices, 5, 65536, true);
            array->create_volume("block", 5);
            block_volume block(array, "block", 1536, true);
            check(block.io_limit_blocks() == 240, "packed 4Kn RAID5 admits five complete data stripes");
            block.write(0, data);
            block.flush();
            const auto seq = array->checkpoint_sequence();
            block.write(240, data);
            block.flush();
            check(
                array->checkpoint_sequence() == seq + 1,
                "five stripes publish their headers and checksums in one transaction"
            );
            counters->read = 0;
            check(
                block.prepare_read(37)() == byte_buffer(4096, 37) && counters->read == 4096,
                "one packed random read fetches exactly one 4Kn physical sector"
            );
            counters->corrupt_subrange_bytes = 4096;
            check(
                block.prepare_read(37)() == byte_buffer(4096, 37),
                "bad packed sector falls back to verified native shard"
            );
            counters->corrupt_subrange_bytes = 0;
            const auto zones = array->report_volume("block");
            check(
                std::any_of(zones.begin() + 1, zones.end(), [](auto z) { return z.wp - z.start == 480; }),
                "480 packed 4KiB records consume exactly 480 sectors"
            );
            byte_buffer run(std::size_t{1008} * 4096, 72);
            auto before = array->checkpoint_sequence();
            check(
                block.join_limit_blocks() == 1008 && block.try_join_write(480, run)
                    && array->checkpoint_sequence() == before,
                "already queued writes spanning 21 complete stripes complete without a commit"
            );
            block.flush();
            check(
                array->checkpoint_sequence() == before + 1,
                "already queued writes spanning 21 complete stripes share one certified root"
            );
            block.discard(29, 1);
            block.write(35, byte_buffer(4096, 211));
            block.flush();
            block.scrub();
        }
        for (unsigned missing = 0; missing < 4; ++missing)
        {
            packed.restart({missing});
            block_volume block(block_array(packed), "block");
            check(
                block.recovery_stats().records_read == 0 && block.read(240, 240) == data
                    && block.prepare_read(35)() == byte_buffer(4096, 211) && block.read(29, 1) == byte_buffer(4096)
                    && block.read(1487, 1) == byte_buffer(4096, 72),
                "certified packed data, overwrite and discard recover with any RAID5 member missing"
            );
        }
    }
    {
        struct work_counters
        {
            unsigned flushes = 0, certificates = 0;
            std::size_t read = 0, written = 0;
        };

        auto measure = [&](bool packed)
        {
            native_rig trial(rig);
            for (auto& m : trial.media)
            {
                m = std::make_shared<zoned_media_image>(
                    m->data->identity,
                    physical_geometry{4096, 512, 512, 128, 0},
                    6
                );
            }
            trial.restart();
            auto io = std::make_shared<native_io_counts>();
            io->shared_flush = true;
            std::vector<std::shared_ptr<shared_flush_metadata>> meta;
            for (std::size_t i = 0; i < trial.devices.size(); ++i)
            {
                auto disk = trial.devices[i];
                meta.push_back(std::make_shared<shared_flush_metadata>(trial.metadata.devices[i], disk));
                trial.metadata.devices[i] = meta.back();
                trial.devices[i] = std::make_shared<counted_zoned_device>(disk, io);
            }
            auto array = std::make_shared<stripe_array>(trial.metadata.create(), trial.devices, 5, 65536, true);
            array->create_volume("block", 5);
            block_volume block(array, "block", 600, packed);
            // Admit the destination and align the append cursor for both layouts.
            for (unsigned at = 0; at < 48; at += 16)
            {
                block.write(at, byte_buffer(std::size_t{16} * 4096, 83));
            }
            block.flush();
            for (auto& dev : meta)
            {
                dev->barriers = dev->durable_writes = 0;
            }
            io->read = io->data_flushes = io->written = 0;
            for (unsigned written = 0; written < 480;)
            {
                const auto count = std::min(480 - written, block.join_limit_blocks());
                check(
                    block.try_join_write(48 + written, byte_buffer(static_cast<std::size_t>(count) * 4096, 77)),
                    "queued writes fit the admitted segment"
                );
                written += count;
            }
            block.flush();
            work_counters result;
            result.flushes = io->data_flushes;
            result.read = io->read;
            result.written = io->written;
            for (auto& dev : meta)
            {
                result.flushes += dev->barriers;
                result.certificates += dev->durable_writes;
            }
            check(block.read(527, 1) == byte_buffer(4096, 77), "member-work comparison includes acknowledged data");
            return result;
        };
        auto before = measure(false);
        auto after = measure(true);
        // Since S1-8b the writes complete without commits and one FLUSH commits the window, so both
        // layouts need the same barriers and certificate writes; packing halves the member writes.
        check(
            after.written * 2 == before.written && after.read * 2 == before.read
                && after.certificates == before.certificates && after.flushes == before.flushes,
            "packing halves member writes and data readback at one FLUSH's barriers and certificates"
        );
        std::cout << "  1.875 MiB RAID5 aligned window, legacy/packed member flushes " << before.flushes << "/"
                  << after.flushes << ", durable writes " << before.certificates << "/" << after.certificates
                  << ", member bytes written " << before.written << "/" << after.written << "\n";
    }
    auto io = std::make_shared<native_io_counts>();
    for (auto& dev : rig.devices)
    {
        dev = std::make_shared<counted_zoned_device>(dev, io);
    }
    {
        auto array = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 5, 65536);
        array->create_volume("block", 5);
        block_volume block(array, "block", 64);
        block.write(0, byte_buffer(std::size_t{32} * 4096, 31)); // Allocate the band's first stripe.
        block.flush();
        io->read = 0;
        check(
            block.read(0, 32) == byte_buffer(std::size_t{32} * 4096, 31) && io->read == std::size_t{3} * 65536,
            "a contiguous 128 KiB read verifies the sealed stripe once and reads the remainder from its tail"
        );
        io->read = 0;
        check(
            block.read(1, 1) == byte_buffer(4096, 31) && io->read == 65536,
            "a healthy record reads and checks only its data member"
        );
        io->subrange_reads = true;
        io->read = 0;
        check(
            block.prepare_read(1)() == byte_buffer(4096, 31) && io->read == 8192,
            "4Kn direct read verifies one data record and its header"
        );
        io->corrupt_subrange_bytes = 8192;
        io->read = 0;
        check(
            block.prepare_read(1)() == byte_buffer(4096, 31) && io->read > 8192,
            "bad record retries the protected reconstruction path"
        );
        io->corrupt_subrange_bytes = 0;
        auto before = array->checkpoint_sequence();
        rig.metadata.scheduler->trace.clear();
        block.write(0, byte_buffer(4096, 37));
        block.flush();
        check(array->checkpoint_sequence() == before + 1, "tail, mapping and recovery summary share one commit");
        // S1-7e: the map change rides in the tail's journal transaction, written with FUA to the two
        // RAID5 replicas; no member flushes and no page or certificate is written.
        const auto& trace = rig.metadata.scheduler->trace;
        check(
            std::ranges::count_if(trace, [](const auto& op) { return op.find(":fua:") != std::string::npos; }) == 2
                && std::ranges::none_of(
                    trace,
                    [](const auto& op)
                    { return op.find(":flush") != std::string::npos || op.find(":write:") != std::string::npos; }
                ),
            "a translated write is one journal transaction of two FUA writes"
        );
        before = array->checkpoint_sequence();
        block.write(1, byte_buffer(std::size_t{32} * 4096, 41));
        block.flush();
        check(
            array->checkpoint_sequence() == before + 1,
            "sealed stripe checksum and mapping share the final checkpoint"
        );
    }
    {
        native_rig separate(rig);
        std::shared_ptr<stripe_array> array = block_array(separate);
        block_volume block(array, "block");
        byte_buffer combined(std::size_t{64} * 4096, 23);
        check(block.try_join_write(0, combined), "adjacent requests fit in one protected segment");
        block.flush();
        auto seq = array->checkpoint_sequence();
        check(
            block.try_join_write(0, combined) && array->checkpoint_sequence() == seq,
            "two 128 KiB requests complete without a commit"
        );
        block.flush();
        check(array->checkpoint_sequence() == seq + 1, "two 128 KiB requests share one durable checkpoint");
        check(block.read(32, 32) == byte_buffer(std::size_t{32} * 4096, 23), "second half of joined write is readable");
        check(!block.try_join_write(1, combined), "joined range cannot cross the logical device boundary");
    }
    {
        native_rig separate(rig);
        const std::array<std::uint64_t, 4> keys{63, 2, 41, 7};
        byte_buffer bytes(keys.size() * 4096);
        for (unsigned i = 0; i < keys.size(); ++i)
        {
            std::fill_n(bytes.begin() + static_cast<std::ptrdiff_t>(i) * 4096, 4096, static_cast<std::uint8_t>(91 + i));
        }
        {
            std::shared_ptr<stripe_array> array = block_array(separate);
            block_volume block(array, "block");
            auto seq = array->checkpoint_sequence();
            auto invalid = keys;
            invalid[3] = keys[0];
            check(!block.try_join_write(keys[0], bytes, invalid), "overlapping requests fall back in original order");
            invalid[3] = 64;
            check(
                !block.try_join_write(keys[0], bytes, invalid) && array->checkpoint_sequence() == seq,
                "out of bounds scatter cannot partially publish"
            );
            std::array<std::uint64_t, 64> scattered{};
            for (unsigned i = 0; i < scattered.size(); ++i)
            {
                scattered[i] = i;
            }
            std::swap(scattered[62], scattered[63]);
            check(
                !block.try_join_write(0, byte_buffer(std::size_t{64} * 4096, 23), scattered)
                    && array->checkpoint_sequence() == seq,
                "a large noncontiguous batch falls back before using the legacy map path reserve"
            );
            check(
                block.try_join_write(keys[0], bytes, keys) && array->checkpoint_sequence() == seq,
                "disjoint requests complete without a commit"
            );
            block.flush();
            check(array->checkpoint_sequence() == seq + 1, "disjoint requests share a single checkpoint");
        }
        separate.restart({2});
        block_volume block(block_array(separate), "block");
        for (unsigned i = 0; i < keys.size(); ++i)
        {
            check(
                block.read(keys[i], 1) == byte_buffer(4096, static_cast<std::uint8_t>(91 + i)),
                "scattered fsync recovers the correct LBA and checksum"
            );
        }
    }
    {
        native_rig shared(rig);
        auto ops = std::make_shared<native_io_counts>();
        ops->shared_flush = true;
        for (std::size_t i = 0; i < shared.devices.size(); ++i)
        {
            auto data = shared.devices[i];
            shared.devices[i] = std::make_shared<counted_zoned_device>(data, ops);
            shared.metadata.devices[i] = std::make_shared<shared_flush_metadata>(shared.metadata.devices[i], data);
        }
        {
            auto array = block_array(shared);
            block_volume block(std::move(array), "block");
            block.write(0, byte_buffer(std::size_t{32} * 4096, 81));
            auto commands = ops->commands;
            block.write(0, byte_buffer(std::size_t{32} * 4096, 82));
            block.flush();
            // Translated writes complete without a commit (S1-8b); the FLUSH's barrier flushes each
            // shared data/metadata domain once, and the stripes are written like any other, then their
            // band is closed (RFC 0023 S1-8a removed the dependent-write path).
            check(
                ops->data_flushes == shared.devices.size() && ops->written
                    && ops->commands == commands + shared.devices.size(),
                "same-band appends flush each shared domain once per FLUSH and reuse their band"
            );
            // Verification is on read by default (RFC 0023 5.5): the write reads nothing back, and a
            // read refuses shards that fail their CRCs.
            ops->bad_shard = true;
            block.write(0, byte_buffer(std::size_t{32} * 4096, 83));
            rejects([&] { (void)block.read(0, 1); });
            ops->bad_shard = false;
            block.flush();
        }
        shared.restart({1});
        block_volume block(block_array(shared), "block");
        check(
            block.read(0, 32) == byte_buffer(std::size_t{32} * 4096, 83),
            "the last flushed write is recoverable after one member loss"
        );
    }
    {
        native_rig previous(rig);
        native_rig published(previous);
        {
            std::shared_ptr<stripe_array> array = block_array(published);
            block_volume block(array, "block");
            block.write(0, byte_buffer(std::size_t{32} * 4096, 95));
            // S1-7e: the FLUSH makes the write a journal transaction of the recovery checkpoint's epoch;
            // close() checkpoints, so that the last certificate follows it.
            block.flush();
            array->close();
        }
        // The last certificate is the store's, whichever commit wrote it (RFC 0023 10.2, N7). Tearing it
        // falls back to the recovery checkpoint, whose ring still holds the write.
        published.restart();
        const auto seq = checkpoint_store::assemble(published.metadata.devices, false).sequence();
        const auto bank = (seq % 2) * checkpoint_store::bank_size;
        for (unsigned intact : {0U, 1U, 4U})
        {
            native_rig cut(published);
            for (std::size_t i = intact; i < cut.metadata.media.size(); ++i)
            {
                // Leave a prefix of the new certificate over the old bank.
                const auto from = std::span(previous.metadata.media[i]->bytes).subspan(bank + 31);
                const auto to = std::span(cut.metadata.media[i]->bytes).subspan(bank + 31);
                std::copy_n(from.begin(), checkpoint_store::page_size - 31, to.begin());
            }
            cut.restart();
            check(
                checkpoint_store::assemble(cut.metadata.devices, false).sequence() == (intact ? seq : seq - 1),
                "a certificate torn on every member falls back to the previous one"
            );
            std::shared_ptr<stripe_array> array = block_array(cut);
            block_volume block(array, "block");
            check(
                block.read(0, 1) == byte_buffer(4096, 95),
                "torn certificate sectors cannot expose an incomplete root"
            );
            check(
                array->writable() == (intact != 1),
                "partially published compact root needs repair before accepting writes"
            );
        }
    }
    for (unsigned missing = 0; missing < 4; ++missing)
    {
        rig.restart({missing});
        block_volume block(block_array(rig), "block");
        check(
            !block.recovery_stats().records_read && block.read(0, 1) == byte_buffer(4096, 37)
                && block.read(1, 32) == byte_buffer(std::size_t{32} * 4096, 41),
            "joined roots recover acknowledged data with one member missing"
        );
    }
    rig.restart();
    {
        auto faulty = std::make_shared<parallel_metadata_device>(rig.metadata.media.back());
        rig.metadata.devices.back() = faulty;
        std::shared_ptr<stripe_array> array = block_array(rig);
        block_volume block(array, "block");
        auto sequence = array->checkpoint_sequence();
        faulty->drop_auxiliary_writes = true;
        // S1-7e: map pages reach media only at checkpoints, so the write commits through the journal,
        // whose other replica keeps the group, and the checkpoint's page readback fences the writer.
        block.write(0, byte_buffer(4096, 75));
        block.flush();
        rejects([&] { array->checkpoint(); });
        check(
            array->checkpoint_sequence() == sequence + 1 && !array->writable(),
            "failed joined page readback fences the writer before certificate publication"
        );
    }
    rig.restart();
    block_volume reopened(block_array(rig), "block");
    check(reopened.read(0, 1) == byte_buffer(4096, 75), "the journaled write survives a dropped page");
}

void checkpointed_recovery_boundaries()
{
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        for (auto& media : base.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 2048, 2048, 2, 4}, 6);
        }
        for (auto& media : base.metadata.media)
        {
            media = std::make_shared<media_image>(media->identity, checkpoint_store::media_size + 12_MiB);
        }
        base.restart();
        {
            block_volume block(block_array(base, true), "block", 64);
            block.write(0, byte_buffer(std::size_t{32} * 4096, 31));
            block.flush();
        }
        auto append_suffix = [](native_rig& rig, unsigned mode)
        {
            auto array = block_array(rig);
            auto lease = array->acquire_volume("block");
            auto zones = array->report_volume("block");
            std::uint32_t zone = 0;
            for (std::uint32_t i = 1; i < zones.size(); ++i)
            {
                if (zones[i].wp > zones[i].start)
                {
                    zone = i;
                }
            }
            require(zone != 0, errc::invalid, "suffix fixture missing data");
            byte_buffer bytes;
            auto count = mode == 3 ? 33U : 32U;
            for (unsigned i = 0; i < count; ++i)
            {
                auto record = checkpointed_record(33 + i + (mode == 1 ? 1 : 0), mode == 2 ? 0 : i, 47);
                if (mode == 5 && i == 0)
                {
                    record.back() ^= 1;
                }
                bytes.insert(bytes.end(), record.begin(), record.end());
            }
            array->append_volume("block", zone, bytes, lease);
            if (mode == 4)
            {
                array->append_volume("block", zone == 1 ? 2 : 1, checkpointed_record(65, 32, 53), lease);
            }
            array->flush(); // a durable native suffix the map does not publish
        };
        // S1-8b: records the durable map never published are dead space, never replayed, whatever
        // they hold: a contiguous suffix, a malformed one (modes 1-3, 5) or suffixes in two zones (4).
        native_rig suffix(base);
        append_suffix(suffix, 0);
        std::vector<std::set<std::uint32_t>> losses{{}};
        for (std::uint32_t a = 0; a < config.members; ++a)
        {
            losses.push_back({a});
            if (config.parity() == 2)
            {
                for (std::uint32_t b = a + 1; b < config.members; ++b)
                {
                    losses.push_back({a, b});
                }
            }
        }
        for (const auto& missing : losses)
        {
            suffix.restart(missing);
            auto array = std::make_shared<stripe_array>(
                checkpoint_store::assemble(suffix.metadata.devices, false),
                suffix.devices
            );
            block_volume block(array, "block");
            check(block.recovery_stats().records_read == 0, "read-only recovery reads no native records");
            check(
                block.read(0, 32) == byte_buffer(std::size_t{32} * 4096, 31),
                "an unpublished suffix is dead space under maximum member loss"
            );
            check(!block.writable(), "a read-only assembly stays read-only");
            if (missing.empty())
            {
                block.scrub();
            }
        }
        suffix.restart();
        {
            block_volume block(block_array(suffix), "block");
            check(
                block.recovery_stats().records_read == 0 && block.writable(),
                "healthy recovery accounts the dead suffix before writes"
            );
            block.write(32, byte_buffer(4096, 59));
            block.scrub();
            block.flush();
        }
        suffix.restart();
        {
            block_volume block(block_array(suffix), "block");
            check(
                block.recovery_stats().records_read == 0 && block.read(0, 32) == byte_buffer(std::size_t{32} * 4096, 31)
                    && block.read(32, 1) == byte_buffer(4096, 59),
                "the dead suffix stays unpublished across another restart"
            );
        }
        for (unsigned mode = 1; mode <= 5; ++mode)
        {
            native_rig invalid(base);
            append_suffix(invalid, mode);
            invalid.restart();
            block_volume block(block_array(invalid), "block");
            check(
                block.writable() && block.read(0, 32) == byte_buffer(std::size_t{32} * 4096, 31)
                    && block.read(32, 1) == byte_buffer(4096),
                "malformed or multi-zone unpublished records are dead space"
            );
            block.write(33, byte_buffer(4096, 61));
            block.scrub();
        }
        // Even a well-framed protected summary must satisfy its semantic
        // geometry/population bounds. These mutations deliberately republish
        // malformed context through the public index API, bypassing block_volume.
        for (unsigned mode = 0; mode < 4; ++mode)
        {
            native_rig invalid(base);
            {
                auto array = block_array(invalid);
                auto lease = array->acquire_volume("block");
                auto context = array->index_context("block/block");
                if (mode == 0)
                {
                    context.pop_back();
                }
                else if (mode == 1)
                {
                    context.push_back(0);
                }
                else if (mode == 2)
                {
                    context[0] ^= 1;
                }
                else
                { // Last segment is populated; zero its live count while retaining map entries.
                    std::fill(context.end() - 4, context.end(), 0);
                }
                array->index_apply("block", "block/block", {}, context, lease);
                array->flush();
            }
            invalid.restart();
            rejects([&] { block_volume block(block_array(invalid), "block"); });
        }
        // Resetting a live source, or resetting any unreported generation
        // twice, cannot be explained by a legal zero-live GC reclamation.
        for (unsigned mode = 0; mode < 2; ++mode)
        {
            native_rig invalid(base);
            {
                auto array = block_array(invalid);
                auto lease = array->acquire_volume("block");
                auto zones = array->report_volume("block");
                for (std::uint32_t i = 1; i < zones.size(); ++i)
                {
                    if (zones[i].wp > zones[i].start)
                    {
                        array->manage_volume("block", i, zone_op::reset, lease);
                        if (mode)
                        {
                            array->manage_volume("block", i, zone_op::reset, lease);
                        }
                        break;
                    }
                }
            }
            invalid.restart();
            rejects([&] { block_volume block(block_array(invalid), "block"); });
        }
    }
}

void checkpointed_format_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        {
            auto array = block_array(base, true);
        }
        native_rig control(base);
        {
            block_volume block(block_array(control), "block", 4);
        }
        auto events = control.metadata.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= events; ++point)
            {
                native_rig cut(base);
                bool ack = false;
                {
                    auto array = block_array(cut);
                    cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        block_volume block(std::move(array), "block", 4);
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected checkpointed format I/O fault");
                    }
                }
                cut.restart();
                auto store = checkpoint_store::assemble(cut.metadata.devices);
                if (!store.healthy())
                {
                    store.begin_repair();
                    complete_maintenance(store);
                }
                {
                    auto array = std::make_shared<stripe_array>(std::move(store), cut.devices);
                    auto header = array->report_volume("block").front();
                    std::unique_ptr<block_volume> block;
                    if (header.wp == header.start)
                    {
                        check(!ack, "acknowledged format retains its header");
                        block = std::make_unique<block_volume>(array, "block", 4);
                    }
                    else
                    {
                        block = std::make_unique<block_volume>(array, "block");
                    }
                    check(
                        block->recovery_stats().checkpointed && block->read(0, 4) == byte_buffer(std::size_t{4} * 4096),
                        "format is retryable or recoverable with empty contents"
                    );
                    block->write(0, byte_buffer(std::size_t{4} * 4096, 73));
                    block->scrub();
                }
                for (std::uint32_t a = 0; a < config.members; ++a)
                {
                    for (std::uint32_t b = a; b < config.members; ++b)
                    {
                        if (a != b && config.parity() < 2)
                        {
                            continue;
                        }
                        cut.restart({a, b});
                        block_volume block(block_array(cut), "block");
                        check(
                            block.recovery_stats().records_read == 0
                                && block.read(0, 4) == byte_buffer(std::size_t{4} * 4096, 73),
                            "resumed format protects acknowledged data against maximum loss"
                        );
                        ++scenarios;
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " interrupted checkpointed-format and member-loss scenarios\n";
}

void checkpointed_large_summary()
{
    for (auto config : layouts)
    {
        native_rig rig(config, 512, 601);
        for (auto& media : rig.metadata.media)
        {
            media = std::make_shared<media_image>(media->identity, checkpoint_store::media_size + 16_MiB);
        }
        rig.restart();
        {
            auto array = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 600, 1024);
            array->create_volume("block", 600);
            block_volume block(array, "block", 8);
            block.write(0, byte_buffer(std::size_t{8} * 4096, 67));
            block.discard(3, 1);
            block.scrub();
            check(
                array->index_context("block/block").size() > 8192,
                "large summary exceeds former native descriptor limit"
            );
        }
        rig.restart();
        {
            block_volume block(block_array(rig), "block");
            check(
                block.recovery_stats().records_read == 0 && block.read(7, 1) == byte_buffer(4096, 67)
                    && block.read(3, 1) == byte_buffer(4096),
                "large embedded recovery root reopens with no historical reads"
            );
            block.write(2, byte_buffer(4096, 79));
            block.scrub();
        }
        for (std::uint32_t a = 0; a < config.members; ++a)
        {
            for (std::uint32_t b = a; b < config.members; ++b)
            {
                if (a != b && config.parity() < 2)
                {
                    continue;
                }
                rig.restart({a, b});
                block_volume block(block_array(rig), "block");
                check(
                    block.recovery_stats().records_read == 0 && block.read(2, 1) == byte_buffer(4096, 79)
                        && block.read(7, 1) == byte_buffer(4096, 67),
                    "large protected summary survives maximum member loss"
                );
            }
        }
        rig.restart();
        native_replacement_rig replacement(rig);
        for (auto& [slot, media] : replacement.replacement_metadata)
        {
            (void)slot;
            media = std::make_shared<media_image>(media->identity, checkpoint_store::media_size + 16_MiB);
        }
        replacement.restart();
        {
            auto array = std::make_shared<stripe_array>(
                checkpoint_store::assemble(replacement.base.metadata.devices),
                replacement.base.devices
            );
            array->begin_replacement(replacement.replacements);
            check(
                array->rebuild_status().has_value(),
                "replacement reserves the actual large root plus its annotation"
            );
        }
        replacement.restart();
        {
            auto array = replacement.open();
            check(array->rebuild_status().has_value(), "large-root membership intent survives reopen");
        }
    }
}
} // namespace tau::shora::test
