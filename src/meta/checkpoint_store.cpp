#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/member_phase.hpp>
#include <tau/shora/meta/checkpoint_store.hpp>

#include <algorithm>
#include <chrono>
#include <ranges>
#include <set>
#include <utility>

namespace tau::shora
{
namespace
{
using page = checkpoint_store::auxiliary_page;

// Runs borrow the source pages for the duration of a synchronous
// publication. Queued writes pack only the current 1 MiB window.
struct page_run
{
    std::uint64_t offset;
    std::size_t size;
    std::span<const page> parts;

    page_run(std::span<const page> pages, std::size_t bytes)
        : offset(pages.front().offset)
        , size(bytes)
        , parts(pages)
    {
    }

    // write_verified_pages supplies individual pages without merging.
    page_run(const page& p)
        : page_run({&p, 1}, p.bytes.size())
    {
    }

    void copy_to(std::span<std::uint8_t> dest) const
    {
        for (const auto& p : parts)
        {
            std::ranges::copy(p.bytes, dest.begin());
            dest = dest.subspan(p.bytes.size());
        }
    }
};

bool zero_range(const storage_device& dev, std::uint64_t offset, std::uint64_t length)
{
    const auto size = dev.size();
    require(size >= checkpoint_store::media_size, errc::bounds, "auxiliary member too small");
    const auto capacity = size - checkpoint_store::media_size;
    require(offset <= capacity && length <= capacity - offset, errc::bounds, "auxiliary zero check out of bounds");
    return dev.is_zero(checkpoint_store::media_size + offset, length);
}

struct stage_timer
{
    using clock = std::chrono::steady_clock;
    clock::time_point start = clock::now();

    std::uint64_t lap()
    {
        auto now = clock::now();
        return std::chrono::duration_cast<std::chrono::nanoseconds>(now - std::exchange(start, now)).count();
    }
};

std::uint64_t ns(stage_timer::clock::duration duration)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

using member_times = checkpoint_store::member_times;

// Samples are private to a queue entry until the whole batch has joined.
void account(
    std::span<member_times> members,
    std::span<const io::request_timing> samples,
    std::uint64_t member_times::* phase
)
{
    const auto count = samples.size() / members.size();
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        auto& slot = members[i / count];
        const auto& s = samples[i];
        slot.queue_ns += ns(s.started - s.submitted);
        slot.*phase += ns(s.finished - s.started);
        ++slot.queued_ops;
    }
}

// COW reuse can leave thousands of small, non-adjacent extents in a capture.
// Only reorder disjoint, aligned runs. Keep the original path for short lists
// and for callers of write_verified_pages with arbitrary byte ranges.
bool queue_runs(const auto& runs)
{
    if (runs.size() < 16)
    {
        return false;
    }
    std::uint64_t end = 0;
    for (page_run run : runs)
    {
        if (run.offset < end || run.offset % io::buffer::alignment || !run.size || run.size % io::buffer::alignment
            || run.size > 1_MiB)
        {
            return false;
        }
        end = run.offset + run.size;
    }
    return true;
}

// Each member has at most 1 MiB and 32 operations in flight. The flush
// separates *all* writes from readback. No certificate can be submitted
// until every member has returned every byte and passed verification.
void transfer_runs(
    io::engine& engine,
    const std::vector<std::shared_ptr<storage_device>>& devices,
    const auto& runs,
    checkpoint_store::commit_times& times,
    std::span<member_times> members = {},
    const std::function<void()>& check = {}
)
{
    stage_timer timer;
    std::vector<io::buffer> buffers;
    buffers.reserve(devices.size());
    for (std::size_t i = 0; i < devices.size(); ++i)
    {
        buffers.emplace_back(1_MiB);
    }
    for (bool verify : {false, true})
    {
        for (auto left = std::span(runs); !left.empty();)
        {
            if (check)
            {
                check();
            }
            std::size_t bytes = 0;
            std::size_t count = 0;
            while (count < left.size() && count < 32)
            {
                const auto size = page_run(left[count]).size;
                if (bytes + size > 1_MiB)
                {
                    break;
                }
                bytes += size;
                ++count;
            }
            auto window = left.first(count);
            std::vector<io::request_timing> samples(members.size() * count);
            io::batch batch(engine);
            for (std::size_t i = 0; i < devices.size(); ++i)
            {
                auto& queue = engine.queue_for(devices[i]);
                // add_write borrows a read-only span until the batch
                // joins. Verification still needs one buffer per member.
                auto space = buffers[verify ? i : 0].span();
                for (page_run run : window)
                {
                    auto target = space.first(run.size);
                    const auto offset = checkpoint_store::media_size + run.offset;
                    if (verify)
                    {
                        batch.add_read(queue, offset, target);
                    }
                    else
                    {
                        if (!i)
                        {
                            run.copy_to(target);
                        }
                        batch.add_write(queue, offset, target, false);
                    }
                    if (!members.empty())
                    {
                        batch.time_last(samples[batch.size() - 1]);
                    }
                    space = space.subspan(target.size());
                }
            }
            io::batch::timing elapsed;
            batch.run(&elapsed);
            if (!members.empty())
            {
                account(members, samples, verify ? &member_times::verify_ns : &member_times::write_ns);
            }
            (verify ? times.verify_submit_ns : times.write_submit_ns) += elapsed.submit_ns;
            (verify ? times.verify_wait_ns : times.write_wait_ns) += elapsed.wait_ns;
            times.max_window_ns = std::max(times.max_window_ns, elapsed.submit_ns + elapsed.wait_ns);
            if (verify)
            {
                for (const auto& buffer : buffers)
                {
                    auto space = buffer.span();
                    for (page_run run : window)
                    {
                        for (const auto& p : run.parts)
                        {
                            require(
                                std::ranges::equal(space.first(p.bytes.size()), p.bytes),
                                errc::io,
                                "checkpoint page write verification failed"
                            );
                            space = space.subspan(p.bytes.size());
                        }
                    }
                }
            }
            left = left.subspan(count);
        }
        if (!verify)
        {
            times.write_ns = timer.lap();
            std::vector<io::request_timing> samples(members.size());
            io::batch barrier(engine);
            for (const auto& device : devices)
            {
                barrier.add(engine.queue_for(device), io::opcode::flush);
                if (!members.empty())
                {
                    barrier.time_last(samples[barrier.size() - 1]);
                }
            }
            io::batch::timing elapsed;
            barrier.run(&elapsed);
            if (!members.empty())
            {
                account(members, samples, &member_times::flush_ns);
            }
            times.flush_submit_ns = elapsed.submit_ns;
            times.flush_wait_ns = elapsed.wait_ns;
            times.flush_ns = timer.lap();
        }
    }
    times.verify_ns = timer.lap();
}

struct store_descriptor
{
    std::string pool;
    raid_config config;
    std::uint64_t sequence = 0;
    std::vector<std::string> members;
    std::uint32_t length = 0, checksum = 0;
    std::vector<std::uint32_t> shard_checksums;
    std::optional<byte_buffer> inline_payload;
    byte_buffer fence, receipt;
    std::string incarnation;
    std::uint64_t epoch = 0, transition_sequence = 0;
    std::vector<std::string> previous_members;
};

byte_buffer encode_descriptor(const store_descriptor& d)
{
    encoder e;
    e.string(d.pool);
    e.u8(static_cast<std::uint8_t>(d.config.layout));
    e.u32(d.config.members);
    e.u64(d.sequence);
    e.u64(d.sequence - 1);
    const auto features = d.inline_payload ? 3U : 1U;
    e.u64(!d.fence.empty() ? features | 8U : !d.receipt.empty() ? 17U : features);
    for (const auto& m : d.members)
    {
        e.string(m);
    }
    e.u32(d.length);
    e.u32(d.checksum);
    for (auto sum : d.shard_checksums)
    {
        e.u32(sum);
    }
    e.string(d.incarnation);
    e.u64(d.epoch);
    e.u64(d.transition_sequence);
    for (const auto& m : d.previous_members)
    {
        e.string(m);
    }
    if (d.inline_payload)
    {
        e.blob(*d.inline_payload);
    }
    if (!d.fence.empty())
    {
        e.blob(d.fence);
    }
    if (!d.receipt.empty())
    {
        e.blob(d.receipt);
    }
    return e.bytes;
}

std::vector<std::string> decode_members(decoder& r, std::uint32_t count)
{
    std::vector<std::string> members;
    std::set<std::string> ids;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        auto id = r.string();
        require(
            !id.empty() && id.size() <= 128 && ids.insert(id).second,
            errc::corrupt,
            "invalid/duplicate member identity"
        );
        members.push_back(std::move(id));
    }
    return members;
}

std::size_t differences(const std::vector<std::string>& a, const std::vector<std::string>& b)
{
    require(a.size() == b.size(), errc::corrupt, "membership width changed");
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        n += a[i] != b[i];
    }
    return n;
}

store_descriptor decode_descriptor(const byte_buffer& bytes, bool allow_log = true)
{
    decoder r{bytes};
    store_descriptor d;
    d.pool = r.string();
    d.config.layout = static_cast<raid_layout>(r.u8());
    d.config.members = r.u32();
    d.config.validate();
    d.sequence = r.u64();
    require(d.sequence && r.u64() == d.sequence - 1, errc::corrupt, "invalid checkpoint generation");
    auto features = r.u64();
    // Old readers propagate unsupported from either bank, even before
    // selection. Keep this check ahead of any recoverable decode error.
    const bool fenced = features == 9 || features == 11;
    const bool detached = features == 17;
    if (detached)
    {
        features = 1;
    }
    if (fenced)
    {
        require(allow_log, errc::unsupported, "shoraFS write log required. Finish offline bind or detach before use");
        features -= 8;
    }
    require(features == 1 || features == 3, errc::unsupported, "unsupported checkpoint descriptor features");
    require(!d.pool.empty() && d.pool.size() <= 128, errc::corrupt, "invalid pool identity");
    d.members = decode_members(r, d.config.members);
    d.length = r.u32();
    d.checksum = r.u32();
    require(d.length <= checkpoint_store::max_payload, errc::corrupt, "payload exceeds store limit");
    for (std::uint32_t i = 0; i < d.config.members; ++i)
    {
        d.shard_checksums.push_back(r.u32());
    }
    d.incarnation = r.string();
    d.epoch = r.u64();
    d.transition_sequence = r.u64();
    d.previous_members = decode_members(r, d.config.members);
    if (features == 3)
    {
        d.inline_payload = r.blob(checkpoint_store::page_size);
        require(
            d.inline_payload->size() == d.length && crc32c(*d.inline_payload) == d.checksum,
            errc::corrupt,
            "invalid self-contained checkpoint"
        );
    }
    if (fenced)
    {
        d.fence = r.blob(checkpoint_store::page_size);
        require(!d.fence.empty(), errc::corrupt, "missing write log binding");
    }
    if (detached)
    {
        d.receipt = r.blob(checkpoint_store::page_size);
        require(!d.receipt.empty(), errc::corrupt, "missing detach receipt");
    }
    r.end();
    require(d.incarnation.size() == 36, errc::corrupt, "invalid pool incarnation");
    auto changed = differences(d.members, d.previous_members);
    if (d.epoch == 0)
    {
        require(d.transition_sequence == 0 && changed == 0, errc::corrupt, "invalid initial membership");
    }
    else
    {
        require(
            d.epoch < d.sequence && d.transition_sequence >= 2 && d.transition_sequence <= d.sequence && changed > 0
                && changed <= d.config.parity(),
            errc::corrupt,
            "invalid membership transition"
        );
    }
    return d;
}

byte_buffer certificate(const byte_buffer& descriptor)
{
    encoder e;
    e.u8(2);
    e.blob(descriptor);
    return frame(e.bytes);
}

byte_buffer preparation(const byte_buffer& descriptor, std::uint32_t slot, const byte_buffer& shard)
{
    encoder e;
    e.u8(1);
    e.blob(descriptor);
    e.u32(slot);
    e.blob(shard);
    return frame(e.bytes);
}

std::optional<byte_buffer> read_certificate(const storage_device& dev, std::size_t bank, bool allow_log = false)
{
    try
    {
        auto b = unframe(dev.read(bank * checkpoint_store::bank_size, checkpoint_store::page_size));
        decoder r{b};
        require(r.u8() == 2, errc::corrupt, "not a certificate");
        auto raw = r.blob(checkpoint_store::page_size);
        r.end();
        auto d = decode_descriptor(raw, allow_log);
        require(d.sequence % 2 == bank, errc::corrupt, "misdirected certificate");
        require(
            std::find(d.members.begin(), d.members.end(), dev.identity()) != d.members.end(),
            errc::corrupt,
            "foreign certificate location"
        );
        return raw;
    }
    catch (const error& e)
    {
        if (e.code == errc::unsupported)
        {
            throw;
        }
        return {};
    }
}

std::optional<byte_buffer> read_shard(
    const storage_device& dev,
    const byte_buffer& raw,
    std::uint32_t slot,
    const store_descriptor& d
)
{
    try
    {
        auto b = unframe(dev.read(
            (d.sequence % 2) * checkpoint_store::bank_size + checkpoint_store::page_size,
            checkpoint_store::bank_size - checkpoint_store::page_size
        ));
        decoder r{b};
        require(
            r.u8() == 1 && r.blob(checkpoint_store::page_size) == raw && r.u32() == slot,
            errc::corrupt,
            "preparation identity mismatch"
        );
        auto shard = r.blob(checkpoint_store::max_payload);
        r.end();
        require(crc32c(shard) == d.shard_checksums[slot], errc::corrupt, "shard checksum mismatch");
        return shard;
    }
    catch (const error& e)
    {
        if (e.code == errc::unsupported)
        {
            throw;
        }
        return {};
    }
}

void validate_job(const checkpoint_store::maintenance_state& j)
{
    auto a = decode_descriptor(j.base_descriptor, false);
    auto b = decode_descriptor(j.next_descriptor, false);
    require(
        a.sequence < UINT64_MAX && b.sequence == a.sequence + 1 && a.pool == b.pool && a.incarnation == b.incarnation
            && a.config.layout == b.config.layout && a.config.members == b.config.members
            && j.payload_suffix.size() <= checkpoint_store::max_payload_suffix
            && b.length == a.length + j.payload_suffix.size(),
        errc::corrupt,
        "invalid maintenance descriptors"
    );
    if (j.payload_suffix.empty())
    {
        require(
            a.checksum == b.checksum && a.shard_checksums == b.shard_checksums,
            errc::corrupt,
            "repair changed payload checksums"
        );
    }
    auto changed = differences(a.members, b.members);
    require(j.payload_suffix.empty() || changed, errc::corrupt, "payload annotation needs a membership change");
    if (changed)
    {
        require(
            changed <= a.config.parity() && a.epoch < UINT64_MAX && b.epoch == a.epoch + 1
                && b.previous_members == a.members && b.transition_sequence == b.sequence,
            errc::corrupt,
            "invalid replacement intent"
        );
    }
    else
    {
        require(
            b.epoch == a.epoch && b.previous_members == a.previous_members
                && b.transition_sequence == a.transition_sequence,
            errc::corrupt,
            "invalid repair intent"
        );
    }
    require(
        j.version && j.phase <= checkpoint_store::maintenance_state::phase_kind::publish && j.member < b.config.members
            && j.offset <= checkpoint_store::bank_size - checkpoint_store::page_size
            && (j.phase == checkpoint_store::maintenance_state::phase_kind::copy || j.offset == 0),
        errc::corrupt,
        "invalid maintenance cursor"
    );
}

byte_buffer encode_job(const checkpoint_store::maintenance_state& j)
{
    validate_job(j);
    encoder e;
    e.u8(3);
    e.blob(j.base_descriptor);
    e.blob(j.next_descriptor);
    e.u64(j.version);
    e.u8(static_cast<std::uint8_t>(j.phase));
    e.u32(j.member);
    e.u64(j.offset);
    if (!j.payload_suffix.empty())
    {
        e.u32(1);
        e.blob(j.payload_suffix);
    }
    auto bytes = frame(e.bytes);
    require(
        bytes.size() <= checkpoint_store::maintenance_page_size,
        errc::no_space,
        "maintenance descriptor too large"
    );
    bytes.resize(checkpoint_store::maintenance_page_size);
    return bytes;
}

std::optional<checkpoint_store::maintenance_state> read_job(const storage_device& dev, std::size_t slot)
{
    try
    {
        auto b = unframe(dev.read(
            checkpoint_store::maintenance_offset + slot * checkpoint_store::maintenance_page_size,
            checkpoint_store::maintenance_page_size
        ));
        decoder r{b};
        require(r.u8() == 3, errc::corrupt, "not a maintenance record");
        checkpoint_store::maintenance_state j;
        j.base_descriptor = r.blob(checkpoint_store::page_size);
        j.next_descriptor = r.blob(checkpoint_store::page_size);
        j.version = r.u64();
        j.phase = static_cast<checkpoint_store::maintenance_state::phase_kind>(r.u8());
        j.member = r.u32();
        j.offset = r.u64();
        if (r.pos != r.bytes.size())
        {
            require(r.u32() == 1, errc::unsupported, "unknown maintenance annotation version");
            j.payload_suffix = r.blob(checkpoint_store::max_payload_suffix);
            require(!j.payload_suffix.empty(), errc::corrupt, "empty maintenance annotation");
        }
        r.end();
        validate_job(j);
        auto next = decode_descriptor(j.next_descriptor);
        require(
            j.version % 2 == slot
                && std::find(next.members.begin(), next.members.end(), dev.identity()) != next.members.end(),
            errc::corrupt,
            "misdirected maintenance record"
        );
        return j;
    }
    catch (const error& e)
    {
        if (e.code == errc::unsupported)
        {
            throw;
        }
        return {};
    }
}

bool all_zero(const byte_buffer& bytes)
{
    return std::all_of(bytes.begin(), bytes.end(), [](auto b) { return b == 0; });
}
} // namespace

std::shared_ptr<storage_device> checkpoint_store::find_device(const std::string& id) const
{
    auto it = std::find_if(devices_.begin(), devices_.end(), [&](const auto& dev) { return dev->identity() == id; });
    return it == devices_.end() ? nullptr : *it;
}

std::vector<std::shared_ptr<storage_device>> checkpoint_store::current_devices() const
{
    std::vector<std::shared_ptr<storage_device>> result;
    result.reserve(members_.size());
    for (const auto& id : members_)
    {
        result.push_back(find_device(id));
    }
    return result;
}

bool checkpoint_store::own_writers(const std::vector<std::string>& members) const
{
    return std::all_of(members.begin(), members.end(), [&](const auto& id) { return writer_leases_.contains(id); });
}

bool checkpoint_store::acquire_writers(const std::vector<std::string>& members)
{
    if (!allow_writes_)
    {
        return false;
    }
    auto leases = writer_leases_;
    for (const auto& id : members)
    {
        auto device = find_device(id);
        if (!device || !device->write_enabled())
        {
            return false;
        }
        if (!leases.contains(id))
        {
            auto lease = device->try_acquire_writer();
            if (!lease)
            {
                return false;
            }
            leases.emplace(id, std::move(lease));
        }
    }
    writer_leases_ = std::move(leases);
    return true;
}

bool checkpoint_store::writable() const
{
    return healthy_ && !poisoned_ && !maintenance_ && own_writers(members_);
}

checkpoint_store checkpoint_store::create(
    std::vector<std::shared_ptr<storage_device>> devices,
    raid_config config,
    std::string pool
)
{
    config.validate();
    require(devices.size() == config.members, errc::invalid, "member count mismatch");
    require(!pool.empty() && pool.size() <= 128, errc::invalid, "invalid pool identity");
    checkpoint_store s;
    s.devices_ = std::move(devices);
    s.config_ = config;
    s.pool_ = std::move(pool);
    s.incarnation_ = random_uuid();
    std::set<std::string> ids;
    for (const auto& dev : s.devices_)
    {
        require(dev && dev->size() >= media_size, errc::invalid, "member too small");
        require(
            !dev->identity().empty() && dev->identity().size() <= 128 && ids.insert(dev->identity()).second,
            errc::invalid,
            "invalid/duplicate device identity"
        );
        require(all_zero(dev->read(0, media_size)), errc::invalid, "refusing to initialize nonempty media");
        s.members_.push_back(dev->identity());
    }
    require(s.acquire_writers(s.members_), errc::resource, "members are read-only or owned by another writer");
    s.healthy_ = true;
    return s;
}

// A native publication may nest the checksum-root and map-root publishers.
// Keep their borrowed page buffers only for the synchronous checkpoint call.
void checkpoint_store::publish_with_pages(std::span<const auxiliary_page> pages, const std::function<void()>& publish)
{
    auto size = auxiliary_size();
    for (const auto& page : pages)
    {
        require(
            page.offset <= size && page.bytes.size() <= size - page.offset,
            errc::bounds,
            "checkpoint page out of bounds"
        );
    }
    auto saved = checkpoint_pages_.size();
    checkpoint_pages_.insert(checkpoint_pages_.end(), pages.begin(), pages.end());
    try
    {
        publish();
    }
    catch (...)
    {
        checkpoint_pages_.resize(saved);
        throw;
    }
    checkpoint_pages_.resize(saved);
}

bool checkpoint_store::shares_flush_domain(std::size_t slot, const storage_device& data) const
{
    const auto meta = find_device(members_.at(slot));
    return meta && data.flush_domain() && data.flush_domain() == meta->flush_domain();
}

void checkpoint_store::commit(std::span<const std::uint8_t> payload)
{
    commit_image(payload, nullptr);
}

void checkpoint_store::commit_image(std::span<const std::uint8_t> payload, const byte_buffer* fence, bool verify)
{
    require(writable(), errc::read_only, "store requires healthy exclusive assembly before writes");
    stage_timer timer;
    commit_times times;
    require(payload.size() <= max_payload, errc::no_space, "experimental checkpoint budget exhausted");
    store_descriptor d;
    if (sequence_)
    {
        d = decode_descriptor(descriptor_);
    }
    else
    {
        d.pool = pool_;
        d.config = config_;
        d.members = members_;
        d.previous_members = members_;
        d.incarnation = incarnation_;
    }
    if (fence)
    {
        require(checkpoint_pages_.empty(), errc::invalid, "write log fence cannot replace native pages");
        d.fence = *fence;
    }
    // Ordinary publications forget the receipt. A bound native edit
    // inherits the fence unless this is the offline context conversion.
    d.receipt = detaching_;
    if (!d.receipt.empty())
    {
        d.fence.clear();
    }
    const bool verify_root = verify || fence || !d.fence.empty() || !d.receipt.empty();
    d.sequence = checked_add(sequence_, 1);
    d.length = static_cast<std::uint32_t>(payload.size());
    d.checksum = crc32c(payload);
    auto shards = encode_shards(config_, payload);
    d.shard_checksums.clear();
    for (const auto& shard : shards)
    {
        d.shard_checksums.push_back(crc32c(shard));
    }
    d.inline_payload.reset();
    auto descriptor = encode_descriptor(d);
    auto cert = certificate(descriptor);
    // A whole protected root that fits in the certificate sector needs no
    // separate prepared shard. Torn copies fail the outer frame checksum.
    // Native edits can carry a fence too. Offline bind and detach still
    // prepare both banks. Neither the pages nor their checks move.
    if (d.receipt.empty() && !checkpoint_pages_.empty()
        && cert.size() + sizeof(std::uint32_t) + payload.size() <= page_size)
    {
        d.inline_payload.emplace(payload.begin(), payload.end());
        descriptor = encode_descriptor(d);
        cert = certificate(descriptor);
    }
    require(cert.size() <= page_size, errc::no_space, "certificate too large");
    cert.resize(page_size);
    std::vector<byte_buffer> prepared;
    for (std::uint32_t i = 0; !d.inline_payload && i < config_.members; ++i)
    {
        auto prep = preparation(descriptor, i, shards[i]);
        require(prep.size() <= bank_size - page_size, errc::no_space, "preparation too large");
        prep.resize((prep.size() + page_size - 1) / page_size * page_size);
        prepared.push_back(std::move(prep));
    }
    const auto offset = (d.sequence % 2) * bank_size;
    const auto devices = current_devices();
    auto pages = checkpoint_pages_;
    std::sort(pages.begin(), pages.end(), [](const auto& a, const auto& b) { return a.offset < b.offset; });
    std::vector<page_run> runs;
    for (std::size_t i = 0; i < pages.size();)
    {
        const auto start = i++;
        auto end = checked_add(pages[start].offset, pages[start].bytes.size());
        while (i < pages.size() && pages[i].offset == end && end - pages[start].offset + pages[i].bytes.size() <= 1_MiB)
        {
            end += pages[i].bytes.size();
            ++i;
        }
        const auto size = static_cast<std::size_t>(end - pages[start].offset);
        runs.emplace_back(std::span(pages).subspan(start, i - start), size);
        times.page_bytes += size;
    }
    if (!runs.empty())
    {
        times.span_bytes = runs.back().offset - runs.front().offset + runs.back().size;
    }
    const bool queued = queue_runs(runs);
    std::vector<byte_buffer> buffers;
    std::vector<auxiliary_page> serial;
    if (!queued)
    {
        for (const auto& run : runs)
        {
            if (run.parts.size() == 1)
            {
                serial.push_back(run.parts.front());
            }
            else
            {
                auto& buf = buffers.emplace_back();
                buf.reserve(run.size);
                for (const auto& part : run.parts)
                {
                    buf.insert(buf.end(), part.bytes.begin(), part.bytes.end());
                }
                serial.push_back({run.offset, buf});
            }
        }
    }
    const byte_buffer invalid(page_size);
    auto members = std::make_shared<std::vector<member_times>>(devices.size());
    times.members = members;
    // Synchronous phases start at dispatch. Include worker launch or
    // earlier serial slots in queue time, never in device service.
    auto phase = [&](auto operation)
    {
        const auto ready = stage_timer::clock::now();
        member_phase(
            devices,
            [&](storage_device& dev, std::size_t i)
            {
                auto& sample = (*members)[i];
                stage_timer service;
                sample.queue_ns += ns(service.start - ready);
                operation(dev, i, sample, service);
            }
        );
    };
    times.encode_ns = timer.lap();
    try
    {
        if (!d.inline_payload)
        {
            phase(
                [&](storage_device& dev, std::size_t, member_times& sample, stage_timer& service)
                {
                    dev.write_durable(offset, invalid);
                    sample.invalidate_ns = service.lap();
                }
            );
        }
        times.invalidate_ns = timer.lap();
        phase(
            [&](storage_device& dev, std::size_t slot, member_times& sample, stage_timer& service)
            {
                if (!d.inline_payload)
                {
                    dev.write(offset + page_size, prepared[slot]);
                }
                if (queued)
                {
                    if (!d.inline_payload)
                    {
                        sample.write_ns = service.lap();
                    }
                    return;
                }
                for (const auto& page : serial)
                {
                    install_.check();
                    dev.write_range(media_size + page.offset, page.bytes);
                }
                if (!d.inline_payload || !runs.empty())
                {
                    sample.write_ns = service.lap();
                }
                dev.flush();
                sample.flush_ns = service.lap();
                const auto verify_page = [&](const auto& page)
                {
                    install_.check();
                    require(
                        std::ranges::equal(dev.read_range(media_size + page.offset, page.bytes.size()), page.bytes),
                        errc::io,
                        "checkpoint page write verification failed"
                    );
                };
                if (d.fence.empty())
                {
                    std::ranges::for_each(std::views::reverse(serial), verify_page);
                }
                else
                {
                    // A log install often spans several adjacent 1 MiB
                    // runs. Verify them in media order as in transfer_runs.
                    std::ranges::for_each(serial, verify_page);
                }
                if (!runs.empty())
                {
                    sample.verify_ns = service.lap();
                }
            }
        );
        times.prepare_ns = timer.lap();
        if (queued)
        {
            transfer_runs(io(), devices, runs, times, *members, [&] { install_.check(); });
            timer.lap();
        }
        if (verify_root && !d.inline_payload)
        {
            // A retry can finish this certificate phase only if every
            // shard was prepared under the identical descriptor.
            member_phase(
                devices,
                [&](storage_device& dev, std::size_t i)
                {
                    require(
                        dev.read(offset + page_size, prepared[i].size()) == prepared[i],
                        errc::io,
                        "checkpoint preparation failed verification"
                    );
                }
            );
        }
        phase(
            [&](storage_device& dev, std::size_t, member_times& sample, stage_timer& service)
            {
                if (d.inline_payload && !d.fence.empty())
                {
                    // All dependencies are already flushed and checked.
                    // Only this sector needs persistence now.
                    dev.write_fua(offset, cert);
                }
                else
                {
                    dev.write_durable(offset, cert);
                }
                if (verify_root)
                {
                    require(
                        dev.read(offset, page_size) == cert,
                        errc::io,
                        "checkpoint certificate failed verification"
                    );
                }
                sample.certificate_ns = service.lap();
            }
        );
        times.certificate_ns = timer.lap();
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
    sequence_ = d.sequence;
    last_commit_ = times;
    last_page_runs_ = runs.size();
    descriptor_ = std::move(descriptor);
    payload_.assign(payload.begin(), payload.end());
}

checkpoint_store checkpoint_store::assemble(std::vector<std::shared_ptr<storage_device>> devices, bool allow_writes)
{
    return select(std::move(devices), allow_writes, false);
}

checkpoint_store checkpoint_store::select(
    std::vector<std::shared_ptr<storage_device>> devices,
    bool allow_writes,
    bool allow_log
)
{
    require(!devices.empty(), errc::unavailable, "no members supplied");
    std::map<std::string, std::shared_ptr<storage_device>> by_id;
    std::map<std::uint64_t, byte_buffer> candidates;
    std::vector<maintenance_state> jobs;
    for (auto& dev : devices)
    {
        require(
            dev && dev->size() >= media_size && by_id.emplace(dev->identity(), dev).second,
            errc::invalid,
            "invalid/duplicate device supplied"
        );
        for (std::size_t bank = 0; bank < 2; ++bank)
        {
            if (auto raw = read_certificate(*dev, bank, allow_log))
            {
                auto d = decode_descriptor(*raw);
                auto [it, inserted] = candidates.emplace(d.sequence, *raw);
                require(inserted || it->second == *raw, errc::corrupt, "conflicting certificates at same generation");
            }
            if (auto job = read_job(*dev, bank))
            {
                jobs.push_back(std::move(*job));
            }
        }
    }
    require(!candidates.empty(), errc::corrupt, "no valid commit certificate");
    auto raw = candidates.rbegin()->second;
    auto current = decode_descriptor(raw);
    std::map<std::uint64_t, store_descriptor> epochs;
    std::set<std::string> known(current.members.begin(), current.members.end());
    std::uint64_t prior_epoch = 0;
    for (const auto& [sequence, bytes] : candidates)
    {
        (void)sequence;
        auto d = decode_descriptor(bytes);
        require(
            d.pool == current.pool && d.incarnation == current.incarnation && d.config.layout == current.config.layout
                && d.config.members == current.config.members && d.epoch >= prior_epoch,
            errc::corrupt,
            "conflicting pool or regressing membership evidence"
        );
        prior_epoch = d.epoch;
        auto [it, inserted] = epochs.emplace(d.epoch, d);
        require(
            inserted
                || (it->second.members == d.members && it->second.previous_members == d.previous_members
                    && it->second.transition_sequence == d.transition_sequence),
            errc::corrupt,
            "conflicting membership within epoch"
        );
        if (!inserted)
        {
            it->second = d;
        }
        known.insert(d.members.begin(), d.members.end());
    }
    for (const auto& [epoch, d] : epochs)
    {
        if (epoch && epochs.contains(epoch - 1))
        {
            require(
                d.previous_members == epochs.at(epoch - 1).members
                    && epochs.at(epoch - 1).sequence < d.transition_sequence,
                errc::corrupt,
                "membership ancestry mismatch"
            );
        }
    }
    std::optional<maintenance_state> forward;
    std::optional<maintenance_state> finishing;
    for (const auto& j : jobs)
    {
        auto base = decode_descriptor(j.base_descriptor);
        auto next = decode_descriptor(j.next_descriptor);
        require(
            base.pool == current.pool && base.incarnation == current.incarnation,
            errc::corrupt,
            "foreign maintenance evidence"
        );
        require(
            base.sequence <= current.sequence,
            errc::corrupt,
            "maintenance proves a newer base than surviving certificates"
        );
        known.insert(next.members.begin(), next.members.end());
        if (j.base_descriptor != raw && j.next_descriptor != raw)
        {
            continue;
        }
        // The previous job's last page can survive the first page of a new
        // intent. Group by direction before comparing progress versions:
        // versions are local to one job, not global sequence numbers.
        auto& pending = j.base_descriptor == raw ? forward : finishing;
        if (pending)
        {
            require(
                pending->base_descriptor == j.base_descriptor && pending->next_descriptor == j.next_descriptor,
                errc::corrupt,
                "conflicting maintenance intents"
            );
            require(pending->payload_suffix == j.payload_suffix, errc::corrupt, "conflicting maintenance annotations");
            if (pending->version == j.version)
            {
                require(encode_job(*pending) == encode_job(j), errc::corrupt, "conflicting maintenance progress");
            }
        }
        if (!pending || j.version > pending->version)
        {
            pending = j;
        }
    }
    auto pending = forward ? forward : finishing;
    for (const auto& [id, dev] : by_id)
    {
        require(
            known.contains(id) || all_zero(dev->read(0, media_size)),
            errc::invalid,
            "foreign/unclaimed member supplied"
        );
    }
    std::vector<std::optional<byte_buffer>> shards(current.config.members);
    byte_buffer committed(current.config.members);
    checkpoint_store s;
    s.devices_ = std::move(devices);
    s.allow_writes_ = allow_writes;
    s.pool_ = current.pool;
    s.incarnation_ = current.incarnation;
    s.members_ = current.members;
    s.config_ = current.config;
    s.sequence_ = current.sequence;
    s.epoch_ = current.epoch;
    s.descriptor_ = raw;
    s.healthy_ = true;
    for (std::uint32_t i = 0; i < current.config.members; ++i)
    {
        auto dev = s.find_device(current.members[i]);
        if (!dev)
        {
            s.healthy_ = false;
            continue;
        }
        if (!current.inline_payload)
        {
            shards[i] = read_shard(*dev, raw, i, current);
        }
        auto cert = read_certificate(*dev, current.sequence % 2, allow_log);
        committed[i] = (current.inline_payload || shards[i]) && cert && *cert == raw;
        s.healthy_ &= committed[i] != 0;
    }
    if (current.inline_payload)
    {
        const auto present = std::count_if(
            current.members.begin(),
            current.members.end(),
            [&](const auto& id) { return by_id.contains(id); }
        );
        require(
            std::cmp_greater_equal(present, current.config.data_members()),
            errc::unavailable,
            "checkpoint assembly exceeds RAID failure budget"
        );
        if (current.config.layout == raid_layout::raid10)
        {
            const auto pairs = current.config.data_members();
            for (unsigned i = 0; i < pairs; ++i)
            {
                require(
                    by_id.contains(current.members[i]) || by_id.contains(current.members[i + pairs]),
                    errc::unavailable,
                    "RAID10 pair unavailable during checkpoint assembly"
                );
            }
        }
        s.payload_ = *current.inline_payload;
    }
    else
    {
        s.payload_ = decode_shards(current.config, shards, current.length);
    }
    require(crc32c(s.payload_) == current.checksum, errc::corrupt, "reconstructed snapshot checksum mismatch");
    if (pending && pending->next_descriptor == raw && s.healthy_)
    {
        pending.reset();
    }
    if (pending)
    {
        if (pending->next_descriptor == raw)
        {
            pending->phase = maintenance_state::phase_kind::publish;
            pending->offset = 0;
            // Reconstruct publication progress from verified certificates, not
            // the hint in the journal. Restarting at member zero forever makes
            // one-step-per-process maintenance stall after its first certificate.
            pending->member =
                static_cast<std::uint32_t>(std::find(committed.begin(), committed.end(), 0) - committed.begin());
            require(
                pending->member < current.config.members,
                errc::corrupt,
                "pending publication has no incomplete member"
            );
        }
        s.maintenance_ = pending;
        s.acquire_writers(decode_descriptor(pending->next_descriptor).members);
        (void)s.maintenance_payload();
    }
    else if (s.healthy_)
    {
        s.acquire_writers(s.members_);
    }
    return s;
}

byte_buffer checkpoint_store::log_fence() const
{
    return decode_descriptor(descriptor_).fence;
}

byte_buffer checkpoint_store::detach_receipt() const
{
    return decode_descriptor(descriptor_).receipt;
}

// A native edit can change every root. A partial certificate fan-out
// still requires a complete, bound predecessor on this same roster.
void checkpoint_store::verify_bound_predecessor(const byte_buffer& fence) const
{
    const auto bank = (sequence_ - 1) % 2;
    const auto devices = current_devices();
    const auto raw =
        require_value(read_certificate(*devices.front(), bank, true), errc::corrupt, "missing predecessor");
    const auto prior = decode_descriptor(raw);
    require(
        prior.sequence == sequence_ - 1 && prior.fence == fence && prior.members == members_
            && prior.incarnation == incarnation_ && prior.epoch == epoch_,
        errc::corrupt,
        "wrong bound predecessor"
    );
    for (std::uint32_t i = 0; i < devices.size(); ++i)
    {
        require(
            read_certificate(*devices[i], bank, true) == raw
                && (prior.inline_payload || read_shard(*devices[i], raw, i, prior)),
            errc::corrupt,
            "incomplete bound predecessor"
        );
    }
}

// Only the offline bound scrub may replace a missing prepared shard.
// Keep every source and the predecessor intact. Reconstruct from this
// read, then check even the missing shards against the certified CRCs.
void checkpoint_store::repair_bound_preparations()
{
    const auto root = decode_descriptor(descriptor_);
    require(!root.fence.empty() && own_writers(members_), errc::read_only, "expected exclusive bound repair");
    if (root.inline_payload)
    {
        return;
    }
    const auto devices = current_devices();
    std::vector<std::optional<byte_buffer>> shards(devices.size());
    for (std::uint32_t i = 0; i < devices.size(); ++i)
    {
        shards[i] = read_shard(*devices[i], descriptor_, i, root);
    }
    require(decode_shards(config_, shards, root.length) == payload_, errc::corrupt, "changed checkpoint source");
    const auto expected = encode_shards(config_, payload_);
    for (std::uint32_t i = 0; i < devices.size(); ++i)
    {
        require(
            crc32c(expected[i]) == root.shard_checksums[i] && (!shards[i] || shards[i] == expected[i]),
            errc::corrupt,
            "unverified checkpoint reconstruction"
        );
    }
    const auto offset = sequence_ % 2 * bank_size + page_size;
    for (std::uint32_t i = 0; i < devices.size(); ++i)
    {
        if (!shards[i])
        {
            auto bytes = preparation(descriptor_, i, expected[i]);
            bytes.resize((bytes.size() + page_size - 1) / page_size * page_size);
            devices[i]->write_durable(offset, bytes);
            require(read_shard(*devices[i], descriptor_, i, root) == expected[i], errc::io, "bad repaired preparation");
        }
    }
}

// Check the selected root or its duplicate on an adjacent bank during
// offline bind or detach. Verify even shards assembly could reconstruct.
// A cut can interrupt the final certificate phase. Finish only that phase,
// under all leases, after the caller verified the complete predecessor.
void checkpoint_store::verify_bank(std::uint64_t sequence, const byte_buffer& fence, bool finish)
{
    const auto bank = sequence % 2;
    const auto devices = current_devices();
    auto expected = decode_descriptor(descriptor_);
    if (sequence != sequence_)
    {
        require(!finish && sequence == sequence_ - 1, errc::invalid, "unexpected checkpoint bank");
        const auto prior = require_value(
            read_certificate(*devices.front(), bank, true),
            errc::corrupt,
            "missing predecessor certificate"
        );
        expected.sequence = sequence;
        const auto previous = decode_descriptor(prior);
        expected.inline_payload = previous.inline_payload;
        if (!expected.receipt.empty())
        {
            require(previous.receipt == expected.receipt, errc::corrupt, "different detach receipts");
        }
        expected.receipt = previous.receipt;
        require(
            !expected.inline_payload || *expected.inline_payload == payload_,
            errc::corrupt,
            "different native root"
        );
    }
    expected.fence = fence;
    const auto raw = encode_descriptor(expected);
    const auto shards = encode_shards(config_, payload_);
    std::vector<std::shared_ptr<storage_device>> missing;
    for (std::uint32_t i = 0; i < devices.size(); ++i)
    {
        const auto& dev = devices[i];
        require(
            expected.inline_payload || read_shard(*dev, raw, i, expected) == shards[i],
            errc::corrupt,
            "invalid write log checkpoint preparation"
        );
        if (read_certificate(*dev, bank, true) != raw)
        {
            require(
                finish && raw == descriptor_ && own_writers(members_),
                errc::corrupt,
                "incomplete write log checkpoint"
            );
            missing.push_back(dev);
        }
    }
    if (!missing.empty())
    {
        auto cert = certificate(raw);
        cert.resize(page_size);
        for (const auto& dev : missing)
        {
            dev->write_durable(bank * bank_size, cert);
        }
        verify_bank(sequence, fence);
    }
    if (finish)
    {
        healthy_ = true;
    }
}

// An invalid, nonblank certificate in every other bank could be a
// newer generation with all its certificates damaged. Refuse to seal a
// rollback even if the surviving generation is individually consistent.
void checkpoint_store::audit_history() const
{
    const auto bank = (sequence_ + 1) % 2;
    bool damaged = false;
    for (const auto& dev : current_devices())
    {
        if (!dev)
        {
            continue;
        }
        if (read_certificate(*dev, bank))
        {
            return;
        }
        damaged |= !all_zero(dev->read(bank * bank_size, page_size));
    }
    // A mixture of erased and damaged headers is just as ambiguous as
    // an entirely corrupt bank. A single blank cannot attest to history.
    require(!damaged, errc::corrupt, "native audit cannot rule out a newer damaged checkpoint");
}

void checkpoint_store::scrub_copies(scrub_report& report) const
{
    // Retain selection's checks for conflicting certificates and stale rosters.
    // Reconstructability requires an independent selection of the same root.
    const auto root = decode_descriptor(descriptor_);
    bool recoverable = false;
    try
    {
        const auto selected = select(devices_, false, !root.fence.empty());
        recoverable = selected.descriptor_ == descriptor_ && selected.payload_ == payload_;
        if (recoverable && selected.healthy())
        {
            return;
        }
    }
    catch (const error&)
    {
        recoverable = false;
    }
    const auto expected = encode_shards(config_, payload_);
    const auto before = report.errors;
    for (std::uint32_t member = 0; member < members_.size(); ++member)
    {
        const auto dev = find_device(members_[member]);
        if (!dev || read_certificate(*dev, sequence_ % 2, true) != descriptor_
            || (!root.inline_payload && read_shard(*dev, descriptor_, member, root) != expected[member]))
        {
            report.add({damage_kind::checkpoint_copy, member, recoverable, sequence_});
        }
    }
    if (before == report.errors)
    {
        report.add({damage_kind::checkpoint_copy, UINT32_MAX, false, sequence_});
    }
}

void checkpoint_store::scrub() const
{
    auto verified = assemble(devices_, false);
    require(verified.sequence_ == sequence_ && verified.payload_ == payload_, errc::corrupt, "scrub state mismatch");
    require(verified.healthy(), errc::unavailable, "scrub found degraded or stale members");
}

std::uint64_t checkpoint_store::auxiliary_size() const
{
    std::uint64_t size = UINT64_MAX;
    for (const auto& id : members_)
    {
        if (auto dev = find_device(id))
        {
            size = std::min(size, dev->size() - media_size);
        }
    }
    return size == UINT64_MAX ? 0 : size;
}

bool checkpoint_store::auxiliary_is_zero(std::uint32_t member, std::uint64_t offset, std::uint64_t length) const
{
    require(member < members_.size(), errc::bounds, "auxiliary member out of bounds");
    auto dev = find_device(members_[member]);
    require(static_cast<bool>(dev), errc::unavailable, "auxiliary member missing");
    return zero_range(*dev, offset, length);
}

void checkpoint_store::require_zero_auxiliary(
    std::uint64_t offset,
    std::uint64_t length,
    const std::string& message
) const
{
    const auto devices = current_devices();
    require(
        !devices.empty() && std::ranges::all_of(devices, [](const auto& dev) { return dev != nullptr; }),
        errc::unavailable,
        "auxiliary member missing"
    );
    // Keep the rejection inside the phase so serial fault models stop on
    // the same member. Parallel workers finish before the caller can publish.
    member_phase(
        devices,
        [&](const storage_device& dev, std::size_t)
        { require(zero_range(dev, offset, length), errc::invalid, message); }
    );
}

byte_buffer checkpoint_store::read_auxiliary(std::uint32_t member, std::uint64_t offset, std::size_t length) const
{
    require(member < members_.size(), errc::bounds, "auxiliary member out of bounds");
    auto dev = find_device(members_[member]);
    require(static_cast<bool>(dev), errc::unavailable, "auxiliary member missing");
    require(
        offset <= dev->size() - media_size && length <= dev->size() - media_size - offset,
        errc::bounds,
        "auxiliary read out of bounds"
    );
    return dev->read_range(media_size + offset, length);
}

// The two native map slots alternate. CoW can also leave small holes
// between index pages. Spend the gap allowance on the shortest seeks
// first. No gap over 128 KiB and at most four times the requested bytes
// per sorted group, including gaps. Never interpret bytes from a hole.
namespace
{
std::size_t merge_distance(const checkpoint_store& store, std::uint64_t base, std::span<const std::uint32_t> slots)
{
    constexpr auto page_size = checkpoint_store::page_size;
    const auto capacity = store.auxiliary_size();
    require(
        !slots.empty() && base <= capacity && slots.back() < (capacity - base) / page_size,
        errc::bounds,
        "auxiliary page out of bounds"
    );
    std::array<std::size_t, 2 + 128_KiB / page_size> counts{};
    for (std::size_t i = 1; i < slots.size(); ++i)
    {
        const auto distance = slots[i] - slots[i - 1];
        if (distance < counts.size())
        {
            ++counts[distance];
        }
    }
    std::size_t extra = 0;
    for (std::size_t distance = 2; distance < counts.size(); ++distance)
    {
        extra += counts[distance] * (distance - 1);
        if (extra > slots.size() * 3)
        {
            return distance - 1;
        }
    }
    return counts.size() - 1;
}

std::size_t run_end(std::span<const std::uint32_t> slots, std::size_t start, std::size_t limit, std::size_t distance)
{
    auto end = start + 1;
    while (end < slots.size() && slots[end] - slots[start] < limit && slots[end] - slots[end - 1] <= distance)
    {
        ++end;
    }
    return end;
}
} // namespace

// Read every copy from media, in parallel across the roster. Keep
// one run in memory. An unreadable gap is not a damaged index page.
void checkpoint_store::read_replicas(
    std::uint64_t base,
    std::span<const std::uint32_t> slots,
    const std::function<bool(std::size_t, replicas)>& visit
)
{
    const auto devices = current_devices();
    const auto limit = std::min(member_transfer, 8_MiB / devices.size()) / page_size;
    const auto distance = merge_distance(*this, base, slots);
    auto& engine = io();
    for (std::size_t start = 0; start < slots.size();)
    {
        install_.check();
        const auto end = run_end(slots, start, limit, distance);
        const auto length = (slots[end - 1] - slots[start] + 1) * page_size;
        const auto offset = media_size + base + slots[start] * page_size;
        std::vector<io::buffer> runs(devices.size());
        io::batch batch(engine);
        for (std::size_t m = 0; m < devices.size(); ++m)
        {
            if (devices[m])
            {
                runs[m] = io::buffer(length);
                batch.add_read(engine.queue_for(devices[m]), offset, runs[m].span());
            }
        }
        batch.run_each();
        std::vector<replicas::value_type> copies(devices.size(), fail(errc::unavailable, "missing replica"));
        std::vector<byte_buffer> retries(devices.size());
        for (auto j = start; j < end; ++j)
        {
            const auto at = (slots[j] - slots[start]) * page_size;
            std::size_t request = 0;
            for (std::uint32_t m = 0; m < devices.size(); ++m)
            {
                if (!devices[m])
                {
                    continue;
                }
                const auto& outcome = batch.result(request++);
                if (outcome)
                {
                    copies[m] = std::span<const std::uint8_t>(runs[m].span().subspan(at, page_size));
                }
                else if (length == page_size)
                {
                    copies[m] = fail(outcome.code(), outcome.message());
                }
                else
                {
                    try
                    {
                        retries[m] = read_auxiliary(m, base + slots[j] * page_size, page_size);
                        copies[m] = std::span<const std::uint8_t>(retries[m]);
                    }
                    catch (const error& e)
                    {
                        copies[m] = fail(e.code, "failed replica read");
                    }
                }
            }
            if (!visit(j, copies))
            {
                return;
            }
        }
        start = end;
    }
}

std::size_t checkpoint_store::read_pages(
    std::uint64_t base,
    std::span<const std::uint32_t> slots,
    const page_reader& visit
)
{
    return read_page_runs(io(), current_devices(), base, slots, visit, merge_distance(*this, base, slots), install_);
}

std::size_t checkpoint_store::read_page_runs(
    io::engine& engine,
    std::span<const std::shared_ptr<storage_device>> devices,
    std::uint64_t base,
    std::span<const std::uint32_t> slots,
    const page_reader& visit,
    std::size_t distance,
    const installation& install,
    const std::atomic<bool>* cancelled
)
{
    std::vector<std::uint32_t> present;
    for (std::uint32_t i = 0; i < devices.size(); ++i)
    {
        if (devices[i])
        {
            present.push_back(i);
        }
    }
    require(!present.empty(), errc::unavailable, "no metadata replicas available");

    struct run
    {
        std::size_t first, end;
        std::uint32_t member;
        io::buffer bytes;
    };

    std::size_t next = 0;
    std::size_t turn = 0;
    std::size_t pages = 0;
    while (next < slots.size() && (!cancelled || !*cancelled))
    {
        install.check();
        std::vector<run> runs;
        io::batch batch(engine);
        std::size_t remaining = 4_MiB / page_size;
        while (next < slots.size() && runs.size() < 32)
        {
            const auto start = next;
            const auto first = slots[start];
            const auto end = run_end(slots, start, 1_MiB / page_size, distance);
            const auto length = slots[end - 1] - first + 1;
            if (length > remaining)
            {
                break;
            }
            const auto member = present[turn++ % present.size()];
            auto& part = runs.emplace_back(run{start, end, member, io::buffer(length * page_size)});
            batch.add_read(engine.queue_for(devices[member]), media_size + base + first * page_size, part.bytes.span());
            remaining -= length;
            next = end;
        }
        batch.run_each(
            [&](std::size_t i)
            {
                const auto& part = runs[i];
                const auto bytes = batch.result(i) ? part.bytes.span() : std::span<const std::uint8_t>{};
                pages += bytes.empty() ? 0 : part.end - part.first;
                for (auto j = part.first; j < part.end; ++j)
                {
                    const auto offset = (slots[j] - slots[part.first]) * page_size;
                    visit(j, part.member, bytes.empty() ? bytes : bytes.subspan(offset, page_size));
                }
            }
        );
    }
    return pages;
}

void checkpoint_store::write_auxiliary(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    require(writable(), errc::read_only, "auxiliary write needs every member writable");
    auto size = auxiliary_size();
    require(offset <= size && bytes.size() <= size - offset, errc::bounds, "auxiliary write out of bounds");
    try
    {
        member_phase(
            current_devices(),
            [&](storage_device& dev, std::size_t)
            {
                dev.write_range(media_size + offset, bytes);
                dev.flush();
            }
        );
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void checkpoint_store::write_verified_pages(std::span<const auxiliary_page> pages)
{
    if (pages.empty())
    {
        return;
    }
    require(writable(), errc::read_only, "auxiliary write needs every member writable");
    const auto size = auxiliary_size();
    for (const auto& page : pages)
    {
        require(
            page.offset <= size && page.bytes.size() <= size - page.offset,
            errc::bounds,
            "auxiliary page out of bounds"
        );
    }
    try
    {
        if (queue_runs(pages))
        {
            commit_times unused;
            transfer_runs(io(), current_devices(), pages, unused);
            return;
        }
        member_phase(
            current_devices(),
            [&](storage_device& dev, std::size_t)
            {
                for (const auto& page : pages)
                {
                    dev.write_range(media_size + page.offset, page.bytes);
                }
                dev.flush();
                for (const auto& page : pages)
                {
                    const auto copy = dev.read_range(media_size + page.offset, page.bytes.size());
                    require(std::ranges::equal(copy, page.bytes), errc::io, "index page write verification failed");
                }
            }
        );
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void checkpoint_store::write_auxiliary_member(
    std::uint32_t member,
    std::uint64_t offset,
    std::span<const std::uint8_t> bytes
)
{
    require(
        writable() && member < members_.size(),
        errc::read_only,
        "auxiliary repair needs writable current membership"
    );
    auto dev = find_device(members_[member]);
    require(
        offset <= dev->size() - media_size && bytes.size() <= dev->size() - media_size - offset,
        errc::bounds,
        "auxiliary repair out of bounds"
    );
    try
    {
        dev->write_range(media_size + offset, bytes);
        dev->flush();
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

std::vector<std::shared_ptr<storage_device>> checkpoint_store::distinct_members(
    std::span<const std::uint32_t> members
) const
{
    require(writable(), errc::read_only, "journal I/O needs every member writable");
    std::vector<std::shared_ptr<storage_device>> devices;
    std::set<std::uint32_t> seen;
    for (auto member : members)
    {
        require(member < members_.size() && seen.insert(member).second, errc::invalid, "invalid journal member list");
        devices.push_back(find_device(members_[member]));
    }
    return devices;
}

void checkpoint_store::write_auxiliary_fua(std::span<const member_write> writes)
{
    std::vector<std::uint32_t> members;
    for (const auto& w : writes)
    {
        members.push_back(w.member);
    }
    const auto devices = distinct_members(members);
    for (std::size_t i = 0; i < writes.size(); ++i)
    {
        const auto size = devices[i]->size() - media_size;
        require(
            writes[i].offset <= size && writes[i].bytes.size() <= size - writes[i].offset,
            errc::bounds,
            "auxiliary FUA write out of bounds"
        );
    }
    // Metadata queues need not preserve submission order. Join each round
    // before issuing any later piece, including one carrying txn_end.
    try
    {
        for (std::size_t at = 0;; at += member_transfer)
        {
            io::batch fua(io());
            bool more = false;
            for (std::size_t i = 0; i < writes.size(); ++i)
            {
                const auto& w = writes[i];
                if (at < w.bytes.size())
                {
                    const auto count = std::min(member_transfer, w.bytes.size() - at);
                    fua.add_write(
                        io().queue_for(devices[i]),
                        media_size + w.offset + at,
                        w.bytes.subspan(at, count),
                        true
                    );
                    more |= at + count < w.bytes.size();
                }
            }
            fua.run();
            if (!more)
            {
                return;
            }
        }
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

void checkpoint_store::flush_members(std::span<const std::uint32_t> members)
{
    const auto devices = distinct_members(members);
    io::batch flushes(io());
    for (const auto& device : devices)
    {
        flushes.add(io().queue_for(device), io::opcode::flush);
    }
    try
    {
        flushes.run();
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

io::engine& checkpoint_store::io()
{
    if (!io_)
    {
        io_ = std::make_shared<io::engine>();
    }
    return *io_;
}

void checkpoint_store::set_io(std::shared_ptr<io::engine> engine)
{
    io_ = std::move(engine);
}

void checkpoint_store::release_io(const storage_device* device)
{
    if (io_)
    {
        io_->release(device);
    }
}

void checkpoint_store::release_io()
{
    if (io_)
    {
        for (const auto& device : devices_)
        {
            io_->release(device.get());
        }
    }
}

std::vector<std::string> checkpoint_store::proposed_members() const
{
    return maintenance_ ? decode_descriptor(maintenance_->next_descriptor).members : members_;
}

bool checkpoint_store::maintenance_writable() const
{
    return allow_writes_ && !poisoned_ && maintenance_ && own_writers(proposed_members());
}

byte_buffer checkpoint_store::maintenance_payload() const
{
    const auto& job = require_value(maintenance_, errc::invalid, "no maintenance payload");
    auto result = payload_;
    auto next = decode_descriptor(job.next_descriptor);
    if (descriptor_ == job.base_descriptor)
    {
        result.insert(result.end(), job.payload_suffix.begin(), job.payload_suffix.end());
    }
    else
    {
        require(
            descriptor_ == job.next_descriptor && result.size() >= job.payload_suffix.size(),
            errc::corrupt,
            "maintenance base changed"
        );
        require(
            std::equal(job.payload_suffix.rbegin(), job.payload_suffix.rend(), result.rbegin()),
            errc::corrupt,
            "maintenance annotation differs from committed payload"
        );
    }
    require(
        result.size() == next.length && crc32c(result) == next.checksum,
        errc::corrupt,
        "maintenance annotated payload mismatch"
    );
    auto shards = encode_shards(config_, result);
    for (std::size_t i = 0; i < shards.size(); ++i)
    {
        require(crc32c(shards[i]) == next.shard_checksums[i], errc::corrupt, "maintenance annotated shard mismatch");
    }
    return result;
}

void checkpoint_store::persist_maintenance()
{
    const auto& job = require_value(maintenance_, errc::invalid, "no maintenance job to persist");
    auto next = decode_descriptor(job.next_descriptor);
    auto record = encode_job(job);
    auto offset = maintenance_offset + (job.version % 2) * maintenance_page_size;
    // An interrupted first intent must never leave a nonempty, unclaimed
    // replacement. Establish its identity on a retained member before touching
    // the new device; recovery can then recognize and resume that destination.
    auto ordered = next.members;
    std::stable_sort(
        ordered.begin(),
        ordered.end(),
        [&](const auto& a, const auto& b)
        {
            auto retained = [&](const auto& id)
            { return std::find(members_.begin(), members_.end(), id) != members_.end(); };
            return retained(a) > retained(b);
        }
    );
    for (const auto& id : ordered)
    {
        auto dev = find_device(id);
        dev->write(offset, record);
        dev->flush();
    }
}

void checkpoint_store::begin_replacement(
    const std::map<std::uint32_t, std::shared_ptr<storage_device>>& replacements,
    std::span<const std::uint8_t> suffix
)
{
    require(!replacements.empty(), errc::invalid, "no replacement devices supplied");
    begin_maintenance(replacements, suffix);
}

void checkpoint_store::begin_repair()
{
    begin_maintenance({});
}

void checkpoint_store::begin_maintenance(
    const std::map<std::uint32_t, std::shared_ptr<storage_device>>& replacements,
    std::span<const std::uint8_t> suffix
)
{
    require(
        allow_writes_ && !poisoned_ && sequence_ && !maintenance_,
        errc::read_only,
        "maintenance requires a clean recovered store"
    );
    require(replacements.size() <= config_.parity(), errc::invalid, "replacement exceeds failure budget");
    auto next = decode_descriptor(descriptor_);
    next.inline_payload.reset();
    next.receipt.clear();
    next.sequence = checked_add(sequence_, 1);
    auto candidates = devices_;
    std::set<std::string> target_ids(members_.begin(), members_.end());
    for (const auto& [slot, dev] : replacements)
    {
        require(
            slot < config_.members && dev && dev->size() >= media_size && dev->write_enabled(),
            errc::invalid,
            "invalid replacement destination"
        );
        require(
            !dev->identity().empty() && dev->identity().size() <= 128 && !find_device(dev->identity())
                && target_ids.insert(dev->identity()).second,
            errc::invalid,
            "replacement identity is not new"
        );
        require(all_zero(dev->read(0, media_size)), errc::invalid, "replacement destination is not empty");
        next.members[slot] = dev->identity();
        candidates.push_back(dev);
    }
    if (!replacements.empty())
    {
        next.epoch = checked_add(epoch_, 1);
        next.previous_members = members_;
        next.transition_sequence = next.sequence;
    }
    require(
        suffix.size() <= max_payload_suffix && payload_.size() + suffix.size() <= max_payload,
        errc::no_space,
        "maintenance annotation exceeds checkpoint budget"
    );
    auto proposed_payload = payload_;
    proposed_payload.insert(proposed_payload.end(), suffix.begin(), suffix.end());
    next.length = static_cast<std::uint32_t>(proposed_payload.size());
    next.checksum = crc32c(proposed_payload);
    next.shard_checksums.clear();
    for (const auto& shard : encode_shards(config_, proposed_payload))
    {
        next.shard_checksums.push_back(crc32c(shard));
    }
    maintenance_state job;
    job.base_descriptor = descriptor_;
    job.next_descriptor = encode_descriptor(next);
    job.payload_suffix.assign(suffix.begin(), suffix.end());
    (void)encode_job(job);
    auto original = devices_;
    devices_ = std::move(candidates);
    if (!acquire_writers(next.members))
    {
        devices_ = std::move(original);
        throw error(errc::resource, "all proposed members must be present and exclusively writable");
    }
    maintenance_ = std::move(job);
    try
    {
        persist_maintenance();
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}

bool checkpoint_store::step_maintenance(std::size_t max_bytes)
{
    require(!poisoned_, errc::invalid, "no resumable maintenance job");
    auto& job = require_value(maintenance_, errc::invalid, "no resumable maintenance job");
    require(max_bytes > 0 && max_bytes <= bank_size, errc::bounds, "invalid rebuild step size");
    auto next = decode_descriptor(job.next_descriptor);
    require(own_writers(next.members), errc::read_only, "maintenance needs every proposed member exclusively writable");
    auto next_payload = maintenance_payload();
    auto shards = encode_shards(config_, next_payload);
    auto offset = (next.sequence % 2) * bank_size;
    try
    {
        // Progress cannot substitute for verified bytes. A stale/corrupt cursor
        // can cause rework, never promotion of an incomplete preparation.
        bool prefix_valid = true;
        if (job.phase != maintenance_state::phase_kind::publish)
        {
            auto cleared = job.phase == maintenance_state::phase_kind::invalidate ? job.member : next.config.members;
            for (std::uint32_t i = 0; i < cleared; ++i)
            {
                prefix_valid &= all_zero(find_device(next.members[i])->read(offset, page_size));
            }
            if (job.phase == maintenance_state::phase_kind::copy)
            {
                for (std::uint32_t i = 0; i <= job.member; ++i)
                {
                    auto expected = preparation(job.next_descriptor, i, shards[i]);
                    auto length = i < job.member ? expected.size() : static_cast<std::size_t>(job.offset);
                    require(length <= expected.size(), errc::corrupt, "rebuild cursor exceeds preparation");
                    expected.resize(length);
                    prefix_valid &= find_device(next.members[i])->read(offset + page_size, length) == expected;
                }
            }
            if (!prefix_valid)
            {
                job.phase = maintenance_state::phase_kind::invalidate;
                job.member = 0;
                job.offset = 0;
            }
        }
        auto dev = find_device(next.members[job.member]);
        if (job.phase == maintenance_state::phase_kind::invalidate)
        {
            dev->write(offset, byte_buffer(page_size));
            dev->flush();
            if (++job.member == config_.members)
            {
                job.phase = maintenance_state::phase_kind::copy;
                job.member = 0;
            }
        }
        else if (job.phase == maintenance_state::phase_kind::copy)
        {
            auto bytes = preparation(job.next_descriptor, job.member, shards[job.member]);
            auto length = std::min<std::size_t>(max_bytes, bytes.size() - job.offset);
            dev->write(offset + page_size + job.offset, std::span(bytes).subspan(job.offset, length));
            dev->flush();
            job.offset += length;
            if (job.offset == bytes.size())
            {
                job.offset = 0;
                if (++job.member == config_.members)
                {
                    job.phase = maintenance_state::phase_kind::publish;
                    job.member = 0;
                }
            }
        }
        else
        {
            for (std::uint32_t i = 0; i < config_.members; ++i)
            {
                require(
                    read_shard(*find_device(next.members[i]), job.next_descriptor, i, next)
                        == std::optional<byte_buffer>(shards[i]),
                    errc::corrupt,
                    "rebuilt preparation failed verification"
                );
            }
            auto cert = certificate(job.next_descriptor);
            dev->write(offset, cert);
            dev->flush();
            if (++job.member == config_.members)
            {
                sequence_ = next.sequence;
                epoch_ = next.epoch;
                members_ = next.members;
                descriptor_ = job.next_descriptor;
                payload_ = std::move(next_payload);
                healthy_ = true;
                maintenance_.reset();
                std::erase_if(
                    writer_leases_,
                    [&](const auto& entry)
                    { return std::find(members_.begin(), members_.end(), entry.first) == members_.end(); }
                );
                return true;
            }
        }
        job.version = checked_add(job.version, 1);
        persist_maintenance();
        return false;
    }
    catch (...)
    {
        poisoned_ = true;
        throw;
    }
}
} // namespace tau::shora
