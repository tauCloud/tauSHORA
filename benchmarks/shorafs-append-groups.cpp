// Compare logical member requests with identical input and cold HDD
// readback. The timing model serializes each host call, including sync.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/maintenance.hpp>
#include "v9-scratch.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr auto volume = "files";
constexpr unsigned count = 129;

void mark(byte_buffer& bytes, unsigned i)
{
    std::fill_n(bytes.begin(), 4_KiB, static_cast<std::uint8_t>(1 + i));
}

void probe(
    raid_layout layout,
    bool staged,
    std::size_t window,
    bool swaps,
    std::optional<bool> deferred = {},
    std::size_t queued = 0
)
{
    const raid_config config{layout, 4};
    auto geometry = hc620_geometry;
    if (queued)
    {
        geometry.max_open = 128;
    }
    v9_rig rig(config, 44, hc620_cmr, geometry);
    std::vector<std::shared_ptr<native_io_counts>> counters;
    auto model = std::make_shared<timing_model>(4);
    for (unsigned i = 0; i < 4; ++i)
    {
        auto member = make_timed_member(model, i, rig.metadata.devices.at(i), rig.devices.at(i));
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = member.data;
        if (queued)
        {
            auto counts = std::make_shared<native_io_counts>();
            counts->queued_write_bytes = queued;
            counts->domain = member.data->flush_domain();
            rig.devices[i] = std::make_shared<counted_zoned_device>(member.data, counts);
            counters.push_back(counts);
        }
    }
    array_options options;
    std::uint64_t tickets = 0;
    if (queued)
    {
        options.test_hook = [&](const char* point, std::uint64_t)
        {
            tickets += std::string_view(point) == "ticket.written";
            return false;
        };
    }
    if (staged)
    {
        options.stripe_stage = std::make_shared<v9_scratch>("stripe", 512_MiB);
    }
    auto a = rig.create(40, 64_KiB, options);
    a->create_volume(volume, 40);
    shora_fs fs(*a, volume, shora_fs::mode::format, 131072, 3);
    fs.configure_split_cache(64_MiB);
    fs.enable_append_batching(true, window, deferred.value_or(false));
    if (staged)
    {
        fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB));
    }
    const auto ino = fs.create("large").ino;
    fs.sync();

    std::array<unsigned, count> order{};
    std::iota(order.begin(), order.end(), 0U);
    if (swaps)
    {
        // One neighboring pair out of order per sixteen requests.
        for (unsigned i = 7; i + 1 < count; i += 16)
        {
            std::swap(order[i], order[i + 1]);
        }
    }
    byte_buffer data(1_MiB);
    std::vector<std::uint64_t> calls;
    const auto start = model->sync();
    const auto before = model->totals();
    const auto initial = a->concurrency_stats();
    tickets = 0;
    for (const auto i : order)
    {
        mark(data, i);
        const auto first = model->sync();
        fs.write(ino, i * 1_MiB, data);
        calls.push_back(model->sync() - first);
    }
    const auto last = model->sync();
    const auto pre = a->concurrency_stats();
    const auto writes = model->totals() - before;
    fs.sync();
    const auto end = model->sync();
    const auto delta = model->totals() - before;
    const auto work = fs.work_counters();
    const auto stage = fs.staging_stats();
    const auto stats = a->concurrency_stats();
    check(!stage.staged && !stage.dirty && !stats.stripe_stage_used_bytes, "unexpected dirty group");
    check(!staged || stage.bypass == count * 1_MiB, "large requests must bypass file staging");
    check(swaps || (window ? work.append_bytes == count * 1_MiB : work.append_bytes == 0), "ordered append accounting");
    auto cut = rig.fork(power_cut_policy::drop_all);
    array_options recover;
    recover.stripe_cache_bytes = 0;
    auto array = cut.open(false, recover);
    shora_fs cold(*array, volume, shora_fs::mode::check);
    cold.configure_cache(0);
    for (unsigned i = 0; i < count; ++i)
    {
        mark(data, i);
        check(cold.read(ino, i * 1_MiB, 1_MiB) == data, "cold readback failed");
    }
    if (queued)
    {
        // Each of these four layouts has >= 2 data members. Up to 8 MiB
        // per group and 64 KiB units imply a maximum 4 MiB member run.
        // Each queued run above 2 MiB yields exactly two simulated writes.
        std::uint64_t wide = 0;
        for (const auto& counts : counters)
        {
            wide += counts->large_runs;
        }
        check(2 * wide <= delta.data_writes, "unexpected wide member accounting");
        std::cout << config.name() << ',' << queued / 1_MiB << ',' << swaps << ',' << deferred.value_or(false) << ','
                  << window / 1_MiB << ',' << count << ',' << work.append_batches << ','
                  << pre.admissions - initial.admissions << ',' << tickets << ',' << stats.peak_member_writes << ','
                  << wide << ',' << delta.data_writes - wide << ',' << delta.zone_commands << ','
                  << delta.drive_zone_reports << ',' << delta.data_write_bytes << ',' << writes.flushes << ','
                  << writes.fua_writes << ',' << delta.flushes << ',' << delta.fua_writes << ','
                  << pre.journal_transactions - initial.journal_transactions << ','
                  << stats.journal_transactions - initial.journal_transactions << ','
                  << stats.full_checkpoints - initial.full_checkpoints << ',' << stage.staged << ','
                  << stats.stripe_staged_bytes - initial.stripe_staged_bytes << '\n'
                  << std::flush;
        return;
    }
    std::ranges::sort(calls);
    constexpr auto p99 = (count * 99 + 99) / 100 - 1;
    const auto ms = [](std::uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    if (deferred)
    {
        std::cout << *deferred << ',' << delta.zone_commands << ',';
    }
    std::cout << config.name() << ',' << staged << ',' << swaps << ',' << window / 1_MiB << ',' << count << ','
              << work.append_batches << ',' << work.append_bytes << ',' << work.overwrite_batches << ',' << stage.staged
              << ',' << stage.bypass << ',' << stats.stripe_staged_bytes << ',' << delta.commands << ','
              << delta.data_writes << ',' << delta.data_write_bytes << ',' << delta.metadata_writes << ','
              << delta.fua_writes << ',' << delta.flushes << ',' << delta.drive_zone_reports << ',' << ms(end - start)
              << ',' << ms(calls[p99]) << ',' << ms(calls.back()) << ',' << ms(end - last) << '\n'
              << std::flush;
}

// Count CLOSE directly. The model charges two REPORTs per zone command.
void packed(raid_layout layout, bool random, bool defer)
{
    const raid_config config{layout, 4};
    v9_rig rig(config, 44, hc620_cmr, {4096, 65536, 65536, 128, 0});
    auto model = std::make_shared<timing_model>(4);
    std::array<unsigned, 4> closes{};
    for (unsigned i = 0; i < 4; ++i)
    {
        auto member = make_timed_member(model, i, rig.metadata.devices.at(i), rig.devices.at(i));
        auto counter = std::make_shared<native_io_counts>();
        counter->domain = member.data->flush_domain();
        counter->before_manage = [&, i](std::uint32_t, zone_op op) { closes[i] += op == zone_op::close; };
        rig.metadata.devices[i] = member.metadata;
        rig.devices[i] = std::make_shared<counted_zoned_device>(member.data, counter);
    }
    array_options options;
    options.stripe_stage = std::make_shared<v9_scratch>("stripe", 512_MiB);
    auto a = rig.create(40, 64_KiB, options);
    a->create_volume(volume, 40);
    shora_fs fs(*a, volume, shora_fs::mode::format, 131072, 3);
    fs.configure_split_cache(64_MiB);
    fs.enable_append_batching(true, 0, defer);
    fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB), true);
    const auto ino = fs.create("probe").ino;
    byte_buffer expected(3_MiB, 7);
    fs.write(ino, 0, expected);
    fs.sync();
    a->checkpoint();

    const auto before = model->totals();
    const auto initial = a->concurrency_stats();
    closes.fill(0);
    std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Reproducible workload.
    const auto writes = random ? 512U : 384U;
    for (unsigned i = 0; i < writes; ++i)
    {
        const auto slot = random ? static_cast<unsigned>(rng() % 768) : (139 * i % 384) * 2;
        const auto offset = slot * 4_KiB;
        const auto data = std::span(expected).subspan(offset, 4_KiB);
        std::ranges::fill(data, static_cast<std::uint8_t>(i % 233 + 9));
        fs.write(ino, offset, data);
    }
    fs.sync();
    const auto delta = model->totals() - before;
    const auto stats = a->concurrency_stats();
    const auto stage = fs.staging_stats();
    check(!stage.dirty && !stats.stripe_stage_used_bytes && !stage.failures, "unexpected dirty pack");
    check(stage.staged == writes * 4_KiB && stage.staged == stage.replaced + stage.drained, "staging mismatch");
    check(random || (stage.packed_runs == 6 && stage.packed_ranges == 384), "incomplete packs");
    check(std::ranges::all_of(closes, [&](auto n) { return n == closes[0]; }), "unbalanced member CLOSE");
    auto cut = rig.fork(power_cut_policy::drop_all);
    array_options recover;
    recover.stripe_cache_bytes = 0;
    auto array = cut.open(false, recover);
    shora_fs cold(*array, volume, shora_fs::mode::check);
    cold.configure_cache(0);
    check(cold.read(ino, 0, expected.size()) == expected, "cold packed readback failed");
    std::cout << config.name() << ',' << random << ',' << defer << ',' << writes << ',' << stage.drained << ','
              << stage.packed_runs << ',' << stage.packed_ranges << ',' << delta.data_writes << ','
              << delta.data_write_bytes << ',' << 4 * closes[0] << ',' << delta.zone_commands << ','
              << delta.drive_zone_reports << ',' << delta.metadata_writes << ',' << delta.fua_writes << ','
              << delta.flushes << ',' << stats.journal_transactions - initial.journal_transactions << ','
              << stats.full_checkpoints - initial.full_checkpoints << ','
              << stats.stripe_staged_bytes - initial.stripe_staged_bytes << ',' << expected.size() << '\n';
}

// Reproduce a fixed order after admission. Four callers hand off only
// after obtaining the real maintenance guard. No wall latency is modeled.
void boundaries(raid_layout layout, bool large, bool staged, std::string_view pattern, bool align)
{
    const raid_config config{layout, 4};
    const auto window = layout == raid_layout::raid5 ? 6U : 8U;
    const auto length = large ? 256 * config.data_members() + 2 * window : 32U;
    const auto logical = large ? 130U : 24U;
    const auto geometry =
        large ? physical_geometry{4096, 65536, 65536, 128, 0} : physical_geometry{4096, 2048, 1536, 16, 16};
    v9_rig rig(config, large ? 260 : 28, hc620_cmr, geometry);
    auto model = std::make_shared<timing_model>(4);
    std::array<std::shared_ptr<native_io_counts>, 4> counters;
    std::array<unsigned, 4> closes{};
    for (unsigned m = 0; m < 4; ++m)
    {
        auto member = make_timed_member(model, m, rig.metadata.devices[m], rig.devices[m]);
        auto counter = std::make_shared<native_io_counts>();
        counter->domain = member.data->flush_domain();
        counter->queued_write_bytes = 16_MiB;
        counter->before_manage = [&, m](std::uint32_t, zone_op op) { closes[m] += op == zone_op::close; };
        rig.metadata.devices[m] = member.metadata;
        rig.devices[m] = std::make_shared<counted_zoned_device>(member.data, counter);
        counters[m] = counter;
    }
    array_options opt;
    opt.index_cache_id = "fs/files";
    opt.index_cache_pages = large ? 65536 : 1024;
    opt.dirty_page_limit = 8192;
    opt.pace_resets = true;
    opt.schedule_reclamation = true;
    opt.deferred_reset_limit = 8;
    if (staged)
    {
        opt.stripe_stage = std::make_shared<v9_scratch>("stripe", 512_MiB);
    }
    auto a = rig.create(logical, 64_KiB, opt);
    a->create_volume(volume, logical);
    shora_fs fs(*a, volume, shora_fs::mode::format, large ? 393216 : 8192, 3);
    fs.configure_cache(large ? 16_MiB : 256_KiB, true);
    fs.configure_split_cache(large ? 64_MiB : 4_MiB);
    fs.enable_append_batching(true, window * 1_MiB, true, align);
    if (staged)
    {
        fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB), true);
    }
    const auto ino = fs.create("file").ino;
    if (pattern == "prefix")
    {
        fs.write(fs.create("prefix").ino, 0, byte_buffer(1_MiB, 42));
    }
    fs.sync();
    closes.fill(0);
    const auto before = model->totals();
    const auto first = a->concurrency_stats();
    const auto old = fs.work_counters();
    const auto prev = fs.staging_stats();
    const auto payload = [](byte_buffer& bytes, unsigned i)
    {
        bytes[0] = static_cast<std::uint8_t>(i);
        bytes[1] = static_cast<std::uint8_t>(1 + i / 256);
    };
    unsigned next = 0;
    std::exception_ptr failed;
    std::mutex order;
    std::condition_variable changed;
    {
        fs_maintenance owner(fs);
        std::array<std::jthread, 4> workers;
        for (unsigned m = 0; m < workers.size(); ++m)
        {
            workers[m] = std::jthread(
                [&, m]
                {
                    try
                    {
                        byte_buffer data(1_MiB);
                        for (unsigned pos = m; pos < length; pos += 4)
                        {
                            auto i = pos;
                            if ((pattern == "swap" && (i == 2 || i == 3))
                                || (pattern == "pairs" && (i % 16 == 2 || i % 16 == 3)))
                            {
                                i ^= 1U;
                            }
                            payload(data, i);
                            std::unique_lock lock(order);
                            changed.wait(lock, [&] { return next == pos || failed; });
                            if (failed)
                            {
                                return;
                            }
                            auto guard = owner.acquire();
                            ++next;
                            lock.unlock();
                            changed.notify_all();
                            fs.write(ino, i * 1_MiB, data);
                        }
                    }
                    catch (...)
                    {
                        const std::scoped_lock lock(order);
                        failed = std::current_exception();
                        changed.notify_all();
                    }
                }
            );
        }
    }
    if (failed)
    {
        std::rethrow_exception(failed);
    }
    const auto pre = model->totals() - before;
    fs.sync();
    const auto d = model->totals() - before;
    const auto end = a->concurrency_stats();
    const auto work = fs.work_counters();
    const auto stage = fs.staging_stats();
    std::uint64_t wide = 0;
    for (const auto& c : counters)
    {
        wide += c->large_runs;
    }
    check(next == length && !stage.dirty && !stage.failures, "incomplete append sequence");
    check(std::ranges::all_of(closes, [&](auto n) { return n == closes[0]; }), "uneven band closure");
    check(d.data_writes >= 2 * wide, "bad large transfer count");
    auto cut = rig.fork(power_cut_policy::drop_all);
    cut.restart();
    std::ranges::reverse(cut.metadata.devices);
    std::ranges::reverse(cut.devices);
    auto reader = cut.open(false);
    shora_fs cold(*reader, volume, shora_fs::mode::check);
    const auto recovered = cold.stat(ino);
    check(recovered && recovered->size == length * 1_MiB, "cold length mismatch");
    byte_buffer expected(1_MiB);
    for (unsigned i = 0; i < length; ++i)
    {
        payload(expected, i);
        check(cold.read(ino, i * 1_MiB, 1_MiB) == expected, "cold append mismatch");
    }
    std::cout << config.name() << ',' << geometry.capacity_blocks / 256 << ',' << staged << ',' << pattern << ','
              << align << ',' << window << ',' << length << ',' << a->journal_layout().dirty_page_limit << ','
              << work.append_calls - old.append_calls << ',' << work.append_batches - old.append_batches << ','
              << work.overwrite_calls - old.overwrite_calls << ',' << end.admissions - first.admissions << ','
              << d.data_writes - wide << ',' << d.data_write_bytes << ',' << d.reads << ',' << d.read_bytes << ','
              << pre.flushes << ',' << pre.fua_writes << ',' << pre.metadata_writes << ',' << d.flushes << ','
              << d.fua_writes << ',' << d.metadata_writes << ',' << d.metadata_write_bytes << ','
              << end.journal_transactions - first.journal_transactions << ','
              << end.full_checkpoints - first.full_checkpoints << ',' << 4 * closes[0] << ',' << d.drive_zone_reports
              << ',' << stage.staged - prev.staged << ',' << end.stripe_staged_bytes - first.stripe_staged_bytes << '\n'
              << std::flush;
}
} // namespace

int main(int argc, const char* const argv[])
try
{
    if (argc == 2 && (std::string_view(argv[1]) == "--boundaries" || std::string_view(argv[1]) == "--full-boundaries"))
    {
        const bool large = std::string_view(argv[1]) == "--full-boundaries";
        std::cout
            << "layout,member_capacity_MiB,staged,order,align,window_MiB,MiB,dirty_pages,append_calls,append_groups,"
               "overwrite_calls,admissions,member_writes,data_bytes,reads,read_bytes,pre_flush,pre_fua,pre_metadata,"
               "flush,fua,metadata,metadata_bytes,journal,checkpoints,close,reports,file_staged,stripe_staged\n";
        for (auto layout : {raid_layout::raid10, raid_layout::raid6, raid_layout::raid5, raid_layout::stripe})
        {
            for (const std::string_view pattern : {"ordered", "prefix", "swap", "pairs"})
            {
                if (large && pattern == "pairs")
                {
                    continue;
                }
                for (bool staged : {false, true})
                {
                    for (bool align : {false, true})
                    {
                        boundaries(layout, large, staged, pattern, align);
                    }
                }
            }
        }
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--packed-close")
    {
        std::cout << "layout,random,defer,writes,drained,packed_runs,packed_ranges,member_writes,data_bytes,closes,"
                     "zone_commands,model_reports,metadata_writes,fua,flushes,journal,checkpoints,"
                     "stripe_stage,cold_bytes\n";
        for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
        {
            for (bool random : {false, true})
            {
                for (bool defer : {false, true})
                {
                    packed(layout, random, defer);
                }
            }
        }
        return 0;
    }
    const bool compare = argc == 2 && std::string_view(argv[1]) == "--band-close";
    if (argc == 2 && std::string_view(argv[1]) == "--queued-runs")
    {
        std::cout << "layout,adapter_MiB,swaps,defer,window_MiB,MiB,groups,admissions_before_sync,tickets,"
                     "peak_member_writes,wide_runs,queued_writes,zone_commands,model_reports,data_bytes,"
                     "pre_flush,pre_fua,total_flush,total_fua,pre_journal,total_journal,total_checkpoint,"
                     "file_staged_bytes,stripe_staged_bytes\n";
        for (auto kind : {raid_layout::raid10, raid_layout::raid5, raid_layout::raid6, raid_layout::stripe})
        {
            probe(kind, true, 0, false, false, 16_MiB);
            for (auto limit : {16_MiB, 2_MiB})
            {
                for (bool swaps : {false, true})
                {
                    if (limit == 2_MiB && swaps)
                    {
                        continue;
                    }
                    for (auto window : {0_MiB, 3_MiB, 4_MiB, 6_MiB, 8_MiB})
                    {
                        probe(kind, true, window, swaps, true, limit);
                    }
                }
            }
        }
        return 0;
    }
    require(
        argc == 1 || compare,
        errc::invalid,
        "expected [--band-close|--queued-runs|--packed-close|--boundaries|--full-boundaries]"
    );
    if (compare)
    {
        std::cout << "deferred,zone_commands,";
    }
    std::cout << std::fixed << std::setprecision(3)
              << "layout,staged,swaps,window_MiB,MiB,append_batches,append_bytes,overwrite_batches,staged_bytes,bypass_"
                 "bytes,stripe_staged_bytes,commands,data_writes,data_bytes,metadata_writes,fua,flushes,reports,model_"
                 "ms,write_p99_ms,write_max_ms,sync_ms\n";
    for (const auto kind : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        for (bool staged : {false, true})
        {
            if (compare)
            {
                for (bool deferred : {false, true})
                {
                    probe(kind, staged, 0, false, deferred);
                }
                continue;
            }
            for (bool swaps : {false, true})
            {
                for (const auto window : {0_MiB, 2_MiB, 3_MiB, 4_MiB, 5_MiB, 6_MiB, 7_MiB, 8_MiB})
                {
                    probe(kind, staged, window, swaps);
                }
            }
        }
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
