// Timing-model benchmark of the native engine (RFC 0023 10.4, increment S1-3).
// Members are in-memory simulators wrapped in timed devices. Command counts are
// exact; every time is virtual and comes from the model, never from a clock.
#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/device/timed_device.hpp>

#include <algorithm>
#include <charconv>
#include <deque>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>

using namespace tau::shora;

namespace
{
constexpr std::uint32_t sector = 4096;
constexpr std::uint64_t zone_bytes = 16_MiB;
// Volumes have four zones, more for a sequential run that needs them (S1-12b); the array keeps one more
// logical zone and one spare band beyond its volume.
constexpr std::uint32_t volume_zones = 4;
constexpr std::uint32_t stripe_unit = 64_KiB;
constexpr std::uint64_t metadata_bytes = 32_MiB;
constexpr std::uint64_t translated_blocks = 4096;

std::uint64_t number(const char* text)
{
    std::string_view s(text);
    std::uint64_t value = 0;
    auto [end, failure] = std::from_chars(s.data(), s.data() + s.size(), value);
    require(failure == std::errc{} && end == s.data() + s.size(), errc::invalid, "invalid benchmark number");
    return value;
}

std::uint64_t next_random(std::uint64_t& state)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

byte_buffer payload(std::size_t bytes, std::uint64_t version)
{
    byte_buffer out(bytes);
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        out[i] = static_cast<std::uint8_t>((version * 131 + i * 7) >> 3);
    }
    return out;
}

raid_config layout_config(const std::string& name, std::uint32_t members)
{
    static const std::map<std::string, raid_layout> layouts{
        {"raid0", raid_layout::stripe},
        {"mirror", raid_layout::mirror},
        {"raid5", raid_layout::raid5},
        {"raid6", raid_layout::raid6},
        {"raid10", raid_layout::raid10}
    };
    auto it = layouts.find(name);
    require(it != layouts.end(), errc::invalid, "unknown benchmark layout");
    raid_config config{it->second, members};
    config.validate();
    return config;
}

struct model_rig
{
    std::shared_ptr<timing_model> model;
    std::shared_ptr<simulation_scheduler> scheduler = std::make_shared<simulation_scheduler>();
    std::shared_ptr<stripe_array> array;
    std::uint32_t volume, logical, physical;

    explicit model_rig(raid_config config, std::uint32_t volume_zones)
        : model(std::make_shared<timing_model>(config.members))
        , volume(volume_zones)
        , logical(volume_zones + 1)
        , physical(volume_zones + 2)
    {
        std::vector<std::shared_ptr<storage_device>> metadata;
        std::vector<std::shared_ptr<zoned_device>> data;
        const physical_geometry geometry{sector, zone_bytes / sector, zone_bytes / sector, 128, 128};
        for (std::uint32_t i = 0; i < config.members; ++i)
        {
            auto id = "disk-" + std::to_string(i);
            auto member = make_timed_member(
                model,
                i,
                std::make_shared<memory_device>(std::make_shared<media_image>(id, metadata_bytes), scheduler),
                std::make_shared<memory_zoned_device>(
                    std::make_shared<zoned_media_image>(id, geometry, physical),
                    scheduler
                )
            );
            metadata.push_back(member.metadata);
            data.push_back(member.data);
        }
        array = std::make_shared<stripe_array>(
            checkpoint_store::create(metadata, config, "native-model"),
            data,
            logical,
            stripe_unit
        );
    }
};

// Virtual latency of each request and the exact counters of the measured phase.
struct recorder
{
    model_rig& rig;
    std::vector<member_io_counters> before, after;
    std::uint64_t start_ns, end_ns = 0;
    stripe_concurrency_stats initial, final_stats;
    std::vector<std::uint64_t> requests, flushes;
    // Requests in flight at once; the synchronous API keeps this at one.
    unsigned in_flight = 0, max_in_flight = 0;
    // Set when the workload chooses the verification policy explicitly.
    std::optional<stripe_verification> verification;

    explicit recorder(model_rig& r)
        : rig(r)
        , before(r.model->counters())
        , start_ns(r.model->sync())
        , initial(r.array->concurrency_stats())
    {
    }

    template <class F>
    void request(F&& operation, bool flush = false)
    {
        const auto begin = rig.model->sync();
        max_in_flight = std::max(max_in_flight, ++in_flight);
        operation();
        --in_flight;
        (flush ? flushes : requests).push_back(rig.model->sync() - begin);
        rig.scheduler->trace.clear();
    }

    void finish()
    {
        end_ns = rig.model->sync();
        after = rig.model->counters();
        final_stats = rig.array->concurrency_stats();
    }
};

double ms(std::uint64_t ns)
{
    return static_cast<double>(ns) / 1e6;
}

std::uint64_t percentile(std::vector<std::uint64_t> samples, unsigned percent)
{
    if (samples.empty())
    {
        return 0;
    }
    std::sort(samples.begin(), samples.end());
    return samples[(samples.size() - 1) * percent / 100];
}

// Writes a JSON object one member at a time; names and strings need no escaping.
class json_writer
{
    std::ostream& out_;
    bool first_ = true;

    std::ostream& name(std::string_view key)
    {
        out_ << (first_ ? "" : ",") << '"' << key << '"' << ':';
        first_ = false;
        return out_;
    }

public:
    explicit json_writer(std::ostream& out)
        : out_(out)
    {
        out_ << '{';
    }

    template <class T>
    json_writer& field(std::string_view key, const T& value)
    {
        name(key) << value;
        return *this;
    }

    json_writer& text(std::string_view key, std::string_view value)
    {
        name(key) << '"' << value << '"';
        return *this;
    }

    json_writer& null(std::string_view key)
    {
        name(key) << "null";
        return *this;
    }

    json_writer& open(std::string_view key)
    {
        name(key) << '{';
        first_ = true;
        return *this;
    }

    json_writer& close()
    {
        out_ << '}';
        first_ = false;
        return *this;
    }
};

void latency(json_writer& json, const std::string& prefix, const std::vector<std::uint64_t>& samples)
{
    std::uint64_t total = 0;
    for (auto s : samples)
    {
        total += s;
    }
    json.field(prefix + "_count", samples.size())
        .field(prefix + "_mean_ms", samples.empty() ? 0.0 : ms(total) / static_cast<double>(samples.size()))
        .field(prefix + "_p50_ms", ms(percentile(samples, 50)))
        .field(prefix + "_p99_ms", ms(percentile(samples, 99)))
        .field(prefix + "_max_ms", ms(samples.empty() ? 0 : *std::max_element(samples.begin(), samples.end())));
}

void report(
    const recorder& r,
    const std::string& layout,
    const std::string& workload,
    std::uint64_t request_bytes,
    std::uint64_t flush_every,
    unsigned queue_depth
)
{
    const auto& model = *r.rig.model;
    const auto elapsed = r.end_ns - r.start_ns;
    member_io_counters c;
    std::ostringstream busy;
    for (std::size_t i = 0; i < r.after.size(); ++i)
    {
        const auto delta = r.after[i] - r.before[i];
        c += delta;
        busy << (i ? "," : "") << delta.busy_ns;
    }
    const auto requests = r.requests.size();
    const auto user_bytes = request_bytes * requests;
    const auto per_request = [&](std::uint64_t value)
    { return static_cast<double>(value) / static_cast<double>(requests); };
    const auto per_byte = [&](std::uint64_t value)
    { return static_cast<double>(value) / static_cast<double>(user_bytes); };
    const auto seconds = static_cast<double>(elapsed) / 1e9;
    const auto checkpoints = r.final_stats.full_checkpoints - r.initial.full_checkpoints;
    const auto transactions = r.final_stats.journal_transactions - r.initial.journal_transactions;
    const auto groups = r.final_stats.journal_groups - r.initial.journal_groups;
    const auto queues = r.rig.array->queues_created();
    const auto& p = model.parameters();
    std::ostringstream out;
    out << std::setprecision(6);
    json_writer json(out);
    json.text("kind", "native-model")
        .text("layout", layout)
        .field("members", model.members())
        .text("workload", workload)
        .field("sector_bytes", sector)
        .field("stripe_unit_bytes", stripe_unit)
        .field("physical_zone_bytes", zone_bytes)
        .field("physical_zones", r.rig.physical)
        .field("logical_zones", r.rig.logical);
    if (r.verification)
    {
        json.text("verification", *r.verification == stripe_verification::on_commit ? "on_commit" : "on_read");
    }
    else
    {
        json.null("verification"); // the engine's default for this path
    }
    json.field("request_bytes", request_bytes)
        .field("requests", requests)
        .field("flush_every", flush_every)
        .field("queue_depth_requested", queue_depth)
        .field("queue_depth_effective", r.max_in_flight)
        .field("user_bytes", user_bytes);
    // Exact counters: command counts of the measured phase, independent of the model.
    json.open("exact")
        .field("flush_requests", r.flushes.size())
        .field("checkpoints", checkpoints)
        .field("journal_transactions", transactions)
        .field("journal_groups", groups)
        .field("fua_requests", r.final_stats.fua_waits.count - r.initial.fua_waits.count)
        .field("dirty_flush_waits", r.final_stats.flush_waits.count - r.initial.flush_waits.count)
        .field("inline_queues", queues.inline_queues)
        .field("thread_queues", queues.threads)
        .field("uring_queues", queues.uring)
        .field("simulated_queues", queues.simulated);
    if (r.flushes.empty())
    {
        json.null("groups_per_flush");
    }
    else
    {
        json.field("groups_per_flush", static_cast<double>(groups) / static_cast<double>(r.flushes.size()));
    }
    json.field("member_commands", c.commands)
        .field("member_flushes", c.flushes)
        .field("member_dirty_flushes", c.dirty_flushes)
        .field("fua_writes", c.fua_writes)
        .field("metadata_writes", c.metadata_writes)
        .field("metadata_write_bytes", c.metadata_write_bytes)
        .field("data_writes", c.data_writes)
        .field("data_write_bytes", c.data_write_bytes)
        .field("reads_during_writes", c.reads)
        .field("read_bytes_during_writes", c.read_bytes)
        .field("zone_commands", c.zone_commands)
        .field("engine_zone_report_calls", c.engine_zone_report_calls)
        .field("drive_zone_reports", c.drive_zone_reports)
        .field("member_flushes_per_request", per_request(c.flushes))
        .field("checkpoints_per_request", per_request(checkpoints))
        .field("metadata_bytes_per_data_byte", per_byte(c.metadata_write_bytes))
        .field("smr_bytes_per_data_byte", per_byte(c.data_write_bytes))
        .field("read_bytes_per_data_byte", per_byte(c.read_bytes))
        .close();
    // Timing model: virtual time, not a measurement.
    json.open("model")
        .field("transfer_mib_per_s", p.transfer_bytes_per_second / 1_MiB)
        .field("seek_ms", ms(p.seek_ns))
        .field("rotation_ms", ms(p.rotation_ns))
        .field("command_ms", ms(p.command_ns))
        .field("virtual_ns", elapsed)
        .field("virtual_mib_per_s", static_cast<double>(user_bytes) / static_cast<double>(1_MiB) / seconds)
        .field("virtual_iops", static_cast<double>(requests) / seconds)
        .field("readback_seeks", c.readback_seeks)
        .field("other_seeks", c.other_seeks)
        .field(
            "readback_seek_share_of_busy",
            static_cast<double>(c.readback_seeks * p.seek_ns) / static_cast<double>(c.busy_ns)
        );
    latency(json, "request", r.requests);
    latency(json, "flush", r.flushes);
    json.field("member_busy_ns", "[" + busy.str() + "]").close().close();
    std::cout << out.str() << '\n';
}

// Writes `count` 1 MiB requests in order through the volume's zones, `depth` in flight (S1-12a): the
// requests go through a volume_view and the model runs queued. A request's virtual completion is when
// the last command issued for it ends (the engine completes a zone's writes in order); before it submits
// another request beyond `depth`, the driver waits for the oldest one. The engine's own verification
// default applies (on_read).
recorder sequential(model_rig& rig, std::uint64_t count, std::uint64_t flush_every, unsigned depth)
{
    rig.array->create_volume("seq", rig.volume);
    const auto zone = rig.array->report_volume_zone("seq", 0);
    auto view = rig.array->open_view("seq");
    const auto blocks = 1_MiB / rig.array->block_size();
    rig.model->set_queued(true);
    recorder r(rig);

    struct slot
    {
        volume_request request;
        byte_buffer bytes;
        std::uint64_t issued = 0, done_at = 0;
    };

    std::deque<slot> flight;
    auto retire = [&]
    {
        auto& oldest = flight.front();
        rig.model->wait_until(oldest.done_at);
        while (!oldest.request.completed)
        {
            view->poll(true);
        }
        require(static_cast<bool>(oldest.request.result), errc::io, "sequential write failed");
        r.requests.push_back(oldest.done_at - oldest.issued);
        flight.pop_front();
        rig.scheduler->trace.clear();
    };
    auto flush = [&]
    {
        while (!flight.empty())
        {
            retire();
        }
        r.request([&] { rig.array->flush(); }, true);
    };
    std::uint64_t index = 0;
    std::uint64_t offset = 0;
    for (std::uint64_t i = 0; i < count; ++i)
    {
        if (flight.size() == depth)
        {
            retire();
        }
        if (offset + blocks > zone.capacity)
        {
            ++index;
            offset = 0;
        }
        require(index < rig.volume, errc::bounds, "sequential workload exceeds the volume");
        auto& s = flight.emplace_back();
        s.bytes = payload(1_MiB, i);
        s.request.op = volume_op::write;
        s.request.lba = index * zone.length + offset;
        s.request.data = s.bytes;
        s.issued = rig.model->now();
        view->submit(s.request);
        s.done_at = rig.model->horizon();
        r.max_in_flight = std::max<unsigned>(r.max_in_flight, static_cast<unsigned>(flight.size()));
        offset += blocks;
        if (flush_every && (i + 1) % flush_every == 0)
        {
            flush();
        }
    }
    if (!flush_every || count % flush_every)
    {
        flush();
    }
    r.finish();
    return r;
}

// Writes `count` 1 MiB requests as `sequential` does, outside the measurement, then reads them back in order,
// one 1 MiB read at a time (S1-15). A read completes within its call, so the model runs in phases (not
// queued): a read's member requests start together and the next read waits for them. Read-ahead and the
// stripe cache make each member request larger. Every read is checked against what was written.
recorder sequential_read(model_rig& rig, std::uint64_t count)
{
    (void)sequential(rig, count, 0, 16);
    rig.model->set_queued(false);
    const auto zone = rig.array->report_volume_zone("seq", 0);
    const auto blocks = static_cast<std::uint32_t>(1_MiB / rig.array->block_size());
    recorder r(rig);
    std::uint64_t index = 0;
    std::uint64_t offset = 0;
    for (std::uint64_t i = 0; i < count; ++i)
    {
        if (offset + blocks > zone.capacity)
        {
            ++index;
            offset = 0;
        }
        r.request(
            [&]
            {
                const auto bytes = rig.array->read_volume("seq", index * zone.length + offset, blocks);
                require(bytes == payload(1_MiB, i), errc::corrupt, "sequential read returned other bytes");
            }
        );
        offset += blocks;
    }
    r.finish();
    return r;
}

// Appends `count` requests of `bytes` round-robin over `zones` volume zones.
recorder appends(
    model_rig& rig,
    std::uint64_t count,
    std::uint64_t flush_every,
    std::size_t bytes,
    std::uint32_t zones,
    bool fua = false
)
{
    rig.array->create_volume("append", volume_zones);
    auto lease = rig.array->acquire_volume("append");
    recorder r(rig);
    for (std::uint64_t i = 0; i < count; ++i)
    {
        const auto data = payload(bytes, i);
        const auto zone = static_cast<std::uint32_t>(i % zones);
        r.request([&] { (void)rig.array->append_volume("append", zone, data, lease, fua); });
        if (flush_every && (i + 1) % flush_every == 0)
        {
            r.request([&] { rig.array->flush(); }, true);
        }
    }
    if (!fua && (!flush_every || count % flush_every))
    {
        r.request([&] { rig.array->flush(); }, true);
    }
    r.finish();
    return r;
}

// Fills a translated volume outside the measurement, then overwrites random 4 KiB blocks.
recorder translated(model_rig& rig, std::uint64_t count, std::uint64_t flush_every)
{
    rig.array->create_volume("block", volume_zones);
    block_volume block(rig.array, "block", translated_blocks);
    const std::uint64_t batch = std::min<std::uint64_t>(32, block.io_limit_blocks());
    for (std::uint64_t lba = 0; lba < translated_blocks; lba += batch)
    {
        block.write(lba, payload(batch * block_volume::block_size, lba));
    }
    block.flush();
    rig.scheduler->trace.clear();
    recorder r(rig);
    std::uint64_t state = 0x7428d1c093a6b5efULL;
    for (std::uint64_t i = 0; i < count; ++i)
    {
        const auto lba = next_random(state) % translated_blocks;
        const auto bytes = payload(block_volume::block_size, translated_blocks + i);
        r.request([&] { block.write(lba, bytes); });
        if (flush_every && (i + 1) % flush_every == 0)
        {
            r.request([&] { block.flush(); }, true);
        }
    }
    if (!flush_every || count % flush_every)
    {
        r.request([&] { block.flush(); }, true);
    }
    r.finish();
    return r;
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        require(
            argc == 6,
            errc::invalid,
            "usage: raid0|mirror|raid5|raid6|raid10 MEMBERS "
            "sequential|sequential-read|append|append-fua|streams|translated COUNT "
            "FLUSH_EVERY"
        );
        const std::string layout = argv[1];
        const auto members = number(argv[2]);
        const std::string workload = argv[3];
        const auto count = number(argv[4]);
        const auto flush_every = number(argv[5]);
        require(members >= 2 && members <= 8, errc::bounds, "benchmark supports 2 to 8 members");
        require(count >= 1 && count <= 100000, errc::bounds, "benchmark request count outside bounded profile");
        const auto config = layout_config(layout, static_cast<std::uint32_t>(members));
        // A sequential run gets as many zones as its 1 MiB requests fill.
        const auto zone_mib = zone_bytes / 1_MiB * config.data_members();
        const auto zones = workload == "sequential" || workload == "sequential-read"
                               ? std::max<std::uint64_t>(volume_zones, (count + zone_mib - 1) / zone_mib)
                               : volume_zones;
        require(zones <= 1000, errc::bounds, "sequential run exceeds the benchmark geometry");
        model_rig rig(config, static_cast<std::uint32_t>(zones));
        if (workload == "sequential")
        {
            report(sequential(rig, count, flush_every, 16), layout, workload, 1_MiB, flush_every, 16);
        }
        else if (workload == "sequential-read")
        {
            report(sequential_read(rig, count), layout, workload, 1_MiB, 0, 1);
        }
        else if (workload == "append")
        {
            report(appends(rig, count, flush_every, 4_KiB, 1), layout, workload, 4_KiB, flush_every, 1);
        }
        else if (workload == "append-fua")
        {
            require(flush_every == 0, errc::invalid, "append-fua does not issue explicit flushes");
            report(appends(rig, count, 0, 4_KiB, 1, true), layout, workload, 4_KiB, 0, 1);
        }
        else if (workload == "streams")
        {
            report(appends(rig, count, flush_every, 128_KiB, 4), layout, workload, 128_KiB, flush_every, 4);
        }
        else if (workload == "translated")
        {
            report(translated(rig, count, flush_every), layout, workload, 4_KiB, flush_every, 1);
        }
        else
        {
            throw error(errc::invalid, "unknown benchmark workload");
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << "native model: " << e.what() << '\n';
        return 1;
    }
}
