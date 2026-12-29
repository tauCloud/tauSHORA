// Four sparse members only. Compare the on-disk checksum budget at creation
// or early checkpoints at a fixed sync cadence. Record I/O and durable prefixes.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <string_view>
#include <thread>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
constexpr auto window = 8_MiB;
constexpr unsigned group_mib = 8;
constexpr unsigned arena_pages = 393216;

// At most one nonzero page per ordinary member run, at the beginning.
// Split off its first sector so the unmodified sparse fixture can share
// all-zero suffixes. The final run also carries a last-MiB marker. Cuts
// are only between completed runs. Count queued attempts above this split.
class sparse_run final : public zoned_device
{
    std::shared_ptr<zoned_device> inner_;
    std::atomic<std::uint64_t>& queued_;

public:
    sparse_run(std::shared_ptr<zoned_device> inner, std::atomic<std::uint64_t>& queued)
        : inner_(std::move(inner))
        , queued_(queued)
    {
    }

    std::size_t queued_write_bytes() const noexcept override
    {
        return 16_MiB;
    }

    const std::string& identity() const override
    {
        return inner_->identity();
    }

    const void* flush_domain() const override
    {
        return inner_->flush_domain();
    }

    std::uint64_t size() const override
    {
        return inner_->size();
    }

    byte_buffer read(std::uint64_t offset, std::size_t n) const override
    {
        return inner_->read(offset, n);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        write_run(offset, bytes, false);
    }

    void write_run(std::uint64_t offset, std::span<const std::uint8_t> bytes, bool durable) override
    {
        check(!durable && bytes.size() == 4_MiB, "unexpected member run");
        if (bytes.front())
        {
            inner_->write(offset, bytes.first(4_KiB));
            offset += 4_KiB;
            bytes = bytes.subspan(4_KiB);
        }
        inner_->write(offset, bytes);
        queued_.fetch_add(1, std::memory_order_relaxed);
    }

    void flush() override
    {
        inner_->flush();
    }

    const physical_geometry& geometry() const override
    {
        return inner_->geometry();
    }

    std::vector<physical_zone> report_zones() const override
    {
        return inner_->report_zones();
    }

    physical_zone report_zone(std::uint32_t zone) const override
    {
        return inner_->report_zone(zone);
    }

    void merge_inventory(std::span<reclaim_observation> dest, std::uint16_t bit) const override
    {
        inner_->merge_inventory(dest, bit);
    }

    void manage_zone(std::uint32_t zone, zone_op op) override
    {
        inner_->manage_zone(zone, op);
    }
};

std::uint8_t marker(unsigned pass, unsigned at, unsigned length)
{
    return (at % group_mib == 0 || at + 1 == length) ? static_cast<std::uint8_t>(31 + pass + at / 8192) : 0;
}

struct prefix
{
    std::uint64_t mib = 0, reads = 0, writes = 0;
};

prefix recover(v9_rig& copy, std::uint64_t ino, unsigned pass, unsigned length, unsigned dirty)
{
    array_options options;
    options.index_cache_id = "fs/data";
    options.index_cache_pages = 65536;
    // Only creation sets the on-disk limit. Supplying the opposite value
    // on assembly must leave it intact. Recovery may write to this fork.
    options.dirty_page_limit = dirty == 4096 ? 8192 : 4096;
    auto a = copy.open(true, options);
    check(a->journal_layout().dirty_page_limit == dirty, "assembly changed the dirty-page budget");
    prefix result;
    for (const auto& member : copy.metadata.simulated)
    {
        result.reads += member->read_bytes;
        result.writes += member->write_bytes;
    }
    shora_fs cold(*a, "data", shora_fs::mode::mount);
    const auto info = require_value(cold.stat(ino), errc::corrupt, "missing test file");
    check(info.size <= length * 1_MiB && info.size % window == 0, "invalid recovered prefix");
    result.mib = info.size / 1_MiB;
    if (result.mib)
    {
        auto verify = [&](unsigned i)
        {
            byte_buffer expected(4_KiB);
            expected.front() = marker(pass, i, length);
            check(cold.read(ino, i * 1_MiB, 4_KiB) == expected, "cold sample mismatch");
        };
        for (unsigned i = 0; i < 256; ++i)
        {
            verify(i * (result.mib - 1) / 255);
        }
        for (unsigned i = 0; i < result.mib; i += group_mib)
        {
            verify(i);
        }
    }
    return result;
}

auto instrument(v9_rig& rig, std::atomic<std::uint64_t>& queued)
{
    auto model = std::make_shared<timing_model>(4);
    for (unsigned i = 0; i < 4; ++i)
    {
        auto m = make_timed_member(model, i, rig.metadata.devices.at(i), rig.devices.at(i));
        rig.metadata.devices[i] = m.metadata;
        rig.devices[i] = std::make_shared<sparse_run>(m.data, queued);
    }
    return model;
}

// Keep the on-disk reserve fixed and use the same sync spacing as the
// full-drive fill. Reopen disposable cuts before and after every sync.
void cadence(raid_layout layout, unsigned target, unsigned scale)
{
    const raid_config cfg{layout, 4};
    auto g = hc620_geometry;
    g.max_open = 128;
    std::atomic<std::uint64_t> queued = 0;
    v9_rig rig(cfg, hc620_physical, hc620_cmr, g);
    auto model = instrument(rig, queued);
    const auto dirty = 12288 / scale;
    const auto interval = 32768 / scale;
    const auto length = 6 * interval;
    array_options opt;
    opt.index_cache_id = "fs/data";
    opt.index_cache_pages = 65536;
    opt.dirty_page_limit = dirty;
    opt.checkpoint_page_target = target;
    auto a = rig.create(hc620_logical, 64_KiB, opt);
    a->create_volume("data", hc620_logical);
    shora_fs fs(*a, "data", shora_fs::mode::format, 2359296, 3);
    fs.enable_append_batching(true, window, true, true);
    fs.configure_split_cache(64_MiB);
    const auto ino = fs.create("series").ino;
    fs.sync();
    check(a->journal_layout().dirty_page_limit == dirty, "different persisted reserve");
    auto before = model->totals();
    auto prev = a->concurrency_stats();
    auto record = [&](std::string_view phase, unsigned end)
    {
        const auto now = model->totals();
        const auto d = now - before;
        const auto s = a->concurrency_stats();
        const auto n = s.full_checkpoints - prev.full_checkpoints;
        check(n <= 1, "more than one checkpoint per observation");
        const bool writing = phase == "write";
        check(queued == (writing ? 4 * interval / group_mib : 0), "unexpected member runs");
        auto copy = rig.fork(power_cut_policy::drop_all);
        const auto p = recover(copy, ino, 1, length, dirty);
        check(p.mib <= end && p.mib >= (writing ? end - interval : end), "lost a synced prefix");
        std::cout << cfg.name() << ',' << dirty << ',' << target << ',' << interval << ',' << end << ',' << phase << ','
                  << a->metadata_bytes() << ',' << n << ',' << (n ? s.last_commit.page_bytes : 0) << ','
                  << s.journal_groups - prev.journal_groups << ',' << queued << ',' << d.data_write_bytes << ','
                  << d.metadata_write_bytes << ',' << d.read_bytes << ',' << d.fua_writes << ',' << d.flushes << ','
                  << p.mib << '\n'
                  << std::flush;
        before = now;
        prev = s;
        queued = 0;
    };
    byte_buffer data(1_MiB);
    for (unsigned i = 0; i < length; ++i)
    {
        data.front() = marker(1, i, length);
        fs.write(ino, i * 1_MiB, data);
        if ((i + 1) % interval == 0)
        {
            record("write", i + 1);
            fs.sync();
            record("sync", i + 1);
        }
    }
    a->checkpoint();
    record("final", length);
}

void trial(raid_layout layout, unsigned dirty, unsigned length)
{
    const raid_config cfg{layout, 4};
    auto g = hc620_geometry;
    g.max_open = 128;
    std::atomic<std::uint64_t> queued = 0;
    v9_rig rig(cfg, hc620_physical, hc620_cmr, g);
    auto model = instrument(rig, queued);
    std::optional<v9_rig> cut;
    std::atomic<bool> watch = false;
    array_options opt;
    opt.index_cache_id = "fs/data";
    opt.index_cache_pages = 65536;
    opt.dirty_page_limit = dirty;
    opt.deferred_reset_limit = 8;
    opt.schedule_reclamation = true;
    opt.pace_resets = true;
    opt.test_hook = [&](const char* point, std::uint64_t)
    {
        if (std::string_view(point) == "barrier.flushed" && watch.exchange(false))
        {
            cut.emplace(rig.fork(power_cut_policy::drop_all));
        }
        return false;
    };
    auto a = rig.create(130, 64_KiB, opt);
    a->create_volume("data", 130);
    shora_fs fs(*a, "data", shora_fs::mode::format, arena_pages, 3);
    fs.enable_append_batching(true, window, true);
    fs.configure_split_cache(64_MiB);
    const auto ino = fs.create("fio").ino;
    fs.sync();
    check(a->journal_layout().dirty_page_limit == dirty, "creation budget");
    std::cout << "layout,dirty_pages,pass_MiB,cmr_member_bytes,phase,appends,checkpoint_after_call_MiB,checkpoints,"
                 "journal_txns,journal_groups,budget_waits,data_requests,data_bytes,cmr_writes,cmr_write_bytes,"
                 "reads,read_bytes,fua,flushes,zone_commands,reports\n";
    std::cerr << "layout,dirty_pages,pass_MiB,pass,cut,prefix_MiB,assembly_cmr_read_bytes,assembly_cmr_write_bytes\n";
    auto before = model->totals();
    auto prev = a->concurrency_stats();
    auto counts = fs.work_counters();
    const auto record = [&](std::string_view phase, unsigned first_checkpoint = 0)
    {
        const auto now = model->totals();
        const auto d = now - before;
        const auto s = a->concurrency_stats();
        const auto w = fs.work_counters();
        std::cout << cfg.name() << ',' << dirty << ',' << length << ',' << a->metadata_bytes() << ',' << phase << ','
                  << w.append_batches - counts.append_batches << ',' << first_checkpoint << ','
                  << s.full_checkpoints - prev.full_checkpoints << ','
                  << s.journal_transactions - prev.journal_transactions << ',' << s.journal_groups - prev.journal_groups
                  << ',' << s.budget_waits - prev.budget_waits << ',' << queued << ',' << d.data_write_bytes << ','
                  << d.metadata_writes << ',' << d.metadata_write_bytes << ',' << d.reads << ',' << d.read_bytes << ','
                  << d.fua_writes << ',' << d.flushes << ',' << d.zone_commands << ',' << d.drive_zone_reports << "\n"
                  << std::flush;
        before = now;
        prev = s;
        counts = w;
        queued = 0;
    };
    const auto reopen = [&](v9_rig& copy, unsigned pass, std::string_view point)
    {
        const auto p = recover(copy, ino, pass, length, dirty);
        std::cerr << cfg.name() << ',' << dirty << ',' << length << ',' << pass << ',' << point << ',' << p.mib << ','
                  << p.reads << ',' << p.writes << '\n';
        return p.mib;
    };

    byte_buffer data(1_MiB);
    for (unsigned pass = 1; pass <= 2; ++pass)
    {
        const std::string name = pass == 1 ? "warm" : "rewrite";
        unsigned first = 0;
        watch = true;
        for (unsigned i = 0; i < length; ++i)
        {
            data.front() = marker(pass, i, length);
            fs.write(ino, i * 1_MiB, data);
            if (!first && (i + 1) % group_mib == 0 && a->concurrency_stats().full_checkpoints != prev.full_checkpoints)
            {
                first = i + 1;
            }
        }
        check(
            queued == 4ULL * (length / group_mib)
                && fs.work_counters().append_batches - counts.append_batches == length / group_mib,
            "split or missing window"
        );
        record(name, first);
        auto pre = rig.fork(power_cut_policy::drop_all);
        fs.sync();
        watch = false;
        record(name + "-sync");
        check(cut.has_value() && fs.stats().live == length * 1_MiB, "missing barrier or incomplete pass");
        check(
            reopen(require_value(cut, errc::corrupt, "no captured fork"), pass, "first-barrier") == 0,
            "early publication"
        );
        cut.reset();
        const auto prior = reopen(pre, pass, "before-sync");
        check(prior == (first ? first - group_mib : 0), "unexpected durable prefix");
        auto ack = rig.fork(power_cut_policy::drop_all);
        check(reopen(ack, pass, "after-sync") == length, "lost acknowledged data");
        if (pass == 1)
        {
            fs.truncate_zero(ino);
            fs.sync();
            record("truncate-sync");
            for (unsigned i = 0; fs.stats().written && i < 260; ++i)
            {
                fs.collect_batch();
            }
            check(!fs.stats().live && !fs.stats().written, "cleanup failed");
            // Attribute asynchronous resets to cleanup, not to the next pass.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            for (;;)
            {
                const auto status = a->concurrency_stats();
                check(!status.resets_failed, "failed reset");
                if (status.resets_done == status.resets_queued)
                {
                    break;
                }
                check(std::chrono::steady_clock::now() < deadline, "reset timeout");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            record("cleanup");
            auto empty = rig.fork(power_cut_policy::drop_all);
            check(reopen(empty, pass, "cleaned") == 0, "reclaimed data returned");
        }
    }
    a->checkpoint();
    record("final-checkpoint");
    auto durable = rig.fork(power_cut_policy::drop_all);
    check(reopen(durable, 2, "after-checkpoint") == length, "lost data at checkpoint");
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string_view layout = argc > 1 ? argv[1] : "";
        const std::string_view pages = argc > 2 ? argv[2] : "";
        const bool smoke = argc > 3 && std::string_view(argv[argc - 1]) == "--smoke";
        const auto args = argc - smoke;
        const std::string_view target = args > 3 ? argv[3] : "";
        const bool series = pages == "--cadence";
        if ((layout != "raid10" && layout != "raid6")
            || (series ? args != 4 || (target != "0" && target != "4096" && target != "8192")
                       : args != 3 || (pages != "4096" && pages != "8192")))
        {
            std::cerr << "usage: shora_fs_v9_overlay raid10|raid6 (4096|8192 or --cadence 0|4096|8192) [--smoke]\n";
            return 2;
        }
        const auto kind = layout == "raid10" ? raid_layout::raid10 : raid_layout::raid6;
        if (series)
        {
            const auto scale = smoke ? 128u : 1u;
            std::cout << "layout,dirty_pages,page_target,interval_MiB,end_MiB,phase,cmr_member_bytes,checkpoints,"
                         "checkpoint_page_bytes,journal_groups,data_requests,data_bytes,cmr_write_bytes,read_bytes,"
                         "fua,flushes,prefix_MiB\n";
            const auto budget = target == "0" ? 0u : target == "4096" ? 4096u : 8192u;
            cadence(kind, budget / scale, scale);
        }
        else
        {
            trial(kind, pages == "4096" ? 4096 : 8192, smoke ? 512 : 32768);
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "ERROR " << e.what() << '\n';
        return 1;
    }
}
