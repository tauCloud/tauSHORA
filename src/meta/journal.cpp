#include <tau/shora/meta/journal.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

namespace tau::shora
{
namespace jf = journal_format;

namespace
{
bool unreadable(const status& s)
{
    return !s && (s.code() == errc::io || s.code() == errc::unavailable);
}

bool same_placement(const jf::replica_config& a, const jf::replica_config& b)
{
    return a.layout == b.layout && a.members == b.members && a.replicas == b.replicas;
}
} // namespace

jf::replica_config journal_replicas(const raid_config& config)
{
    config.validate();
    if (config.layout == raid_layout::raid10)
    {
        return {.layout = jf::replica_layout::mirror_pairs, .members = config.members, .replicas = 2};
    }
    return {
        .layout = jf::replica_layout::rotating,
        .members = config.members,
        .replicas = std::min(config.parity() + 1, config.members),
    };
}

jf::incarnation_id journal_incarnation(const std::string& uuid)
{
    require(uuid.size() == 36, errc::invalid, "invalid incarnation UUID");
    jf::incarnation_id id{};
    std::size_t digits = 0;
    for (std::size_t i = 0; i < uuid.size(); ++i)
    {
        const auto c = uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23)
        {
            require(c == '-', errc::invalid, "invalid incarnation UUID");
            continue;
        }
        int nibble = -1;
        if (c >= '0' && c <= '9')
        {
            nibble = c - '0';
        }
        else if (c >= 'a' && c <= 'f')
        {
            nibble = c - 'a' + 10;
        }
        else if (c >= 'A' && c <= 'F')
        {
            nibble = c - 'A' + 10;
        }
        require(nibble >= 0, errc::invalid, "invalid incarnation UUID");
        auto& byte = id[digits / 2];
        byte = static_cast<std::uint8_t>(digits % 2 == 0 ? nibble << 4 : byte | nibble);
        ++digits;
    }
    return id;
}

// --- journal_transaction ------------------------------------------------------------------------------

journal_transaction::journal_transaction(std::uint32_t group_max_bytes, std::size_t limit_bytes)
    : group_max_(group_max_bytes)
    , limit_(limit_bytes)
{
    require(
        group_max_bytes >= jf::block_bytes && group_max_bytes % jf::block_bytes == 0,
        errc::invalid,
        "journal group size must be a positive multiple of 4 KiB"
    );
}

void journal_transaction::add(const jf::zone_delta& delta)
{
    append(value_or_throw(jf::entry_bytes(delta)), [&](byte_writer& w) { return jf::encode_zone_delta(w, delta); });
}

void journal_transaction::add(const jf::index_delta& delta)
{
    append(value_or_throw(jf::entry_bytes(delta)), [&](byte_writer& w) { return jf::encode_index_delta(w, delta); });
}

void journal_transaction::append(std::size_t bytes, const std::function<status(byte_writer&)>& encode)
{
    // A group of payload p occupies round_up(96 + p, 4 KiB) <= group_max exactly when 96 + p <= group_max.
    const auto capacity = group_max_ - jf::header_bytes;
    require(bytes <= capacity, errc::invalid, "journal entry is larger than a group");
    require(bytes <= limit_ - payload_.size(), errc::no_space, "journal transaction is full");
    const bool fresh = groups_.empty() || groups_.back().bytes + bytes > capacity;
    const auto at = payload_.size();
    payload_.resize(at + bytes);
    byte_writer writer{std::span(payload_).subspan(at)};
    auto encoded = encode(writer);
    if (!encoded || writer.remaining() != 0)
    {
        payload_.resize(at);
        value_or_throw(encoded);
        throw error(errc::invalid, "journal entry size mismatch");
    }
    if (fresh)
    {
        groups_.push_back({.begin = at});
    }
    groups_.back().bytes += bytes;
    ++groups_.back().entries;
}

void journal_transaction::clear()
{
    payload_.clear();
    groups_.clear();
}

std::span<const std::uint8_t> journal_transaction::payload(std::size_t group) const
{
    const auto& g = groups_.at(group);
    return std::span(payload_).subspan(g.begin, g.bytes);
}

std::uint32_t journal_transaction::entries(std::size_t group) const
{
    return groups_.at(group).entries;
}

std::uint64_t journal_transaction::media_bytes() const
{
    std::uint64_t total = 0;
    for (const auto& g : groups_)
    {
        total += jf::group_bytes(static_cast<std::uint32_t>(g.bytes));
    }
    return total;
}

// --- journal --------------------------------------------------------------------------------------------

journal::journal(const jf::journal_descriptor& descriptor, std::uint64_t region_offset)
    : descriptor_(descriptor)
    , region_offset_(region_offset)
{
    value_or_throw(jf::validate(descriptor));
    require(region_offset % journal_chunk_bytes == 0, errc::invalid, "journal region is not 1 MiB aligned");
    start_epoch();
}

void journal::start_epoch()
{
    const auto slots = descriptor_.replicas.members;
    next_lsn_ = descriptor_.next_lsn;
    durable_lsn_ = next_lsn_ - 1;
    tail_.assign(slots, 0);
    prev_.assign(slots, next_lsn_ - 1);
    copies_.assign(slots, 0);
}

std::uint64_t journal::used(std::uint32_t slot) const
{
    return tail_.at(slot);
}

std::vector<std::uint64_t> journal::placed_bytes(const journal_transaction& txn) const
{
    std::vector<std::uint64_t> placed(descriptor_.replicas.members, 0);
    for (std::size_t g = 0; g < txn.groups(); ++g)
    {
        const auto lsn = checked_add(next_lsn_, g);
        const auto bytes = jf::group_bytes(static_cast<std::uint32_t>(txn.payload(g).size()));
        for (std::uint32_t i = 0; i < descriptor_.replicas.replicas; ++i)
        {
            placed[value_or_throw(jf::replica_slot(lsn, i, descriptor_.replicas))] += bytes;
        }
    }
    return placed;
}

bool journal::fits(const journal_transaction& txn) const
{
    const auto placed = placed_bytes(txn);
    for (std::size_t slot = 0; slot < placed.size(); ++slot)
    {
        if (placed[slot] > descriptor_.region_bytes - tail_[slot])
        {
            return false;
        }
    }
    return true;
}

bool journal::checkpoint_near() const
{
    const auto soft = descriptor_.region_bytes / 16 * 7;
    return std::ranges::any_of(tail_, [&](auto used) { return used >= soft; });
}

bool journal::checkpoint_due() const
{
    return std::ranges::any_of(tail_, [&](auto used) { return used >= descriptor_.region_bytes - used; });
}

void journal::commit(checkpoint_store& store, const journal_transaction& txn, const std::function<void()>& barrier)
{
    require(!poisoned_, errc::io, "the journal is poisoned by an earlier failure");
    require(
        txn.group_max_bytes() <= descriptor_.group_max_bytes,
        errc::invalid,
        "journal transaction groups exceed group_max_bytes"
    );
    if (txn.empty())
    {
        return;
    }
    require(store.writable(), errc::read_only, "journal commit needs every member writable");
    // J4: groups go only into the epoch whose checkpoint the store holds, under its roster. This
    // refuses a commit after restart_epoch whose checkpoint failed, and one after a checkpoint or
    // maintenance publication that restart_epoch has not followed.
    require(
        store.sequence() == descriptor_.epoch && store.membership_epoch() == descriptor_.membership
            && store.members().size() == descriptor_.replicas.members
            && descriptor_.region_bytes <= store.auxiliary_size()
            && region_offset_ <= store.auxiliary_size() - descriptor_.region_bytes,
        errc::invalid,
        "journal epoch does not match the store's checkpoint"
    );
    const auto count = txn.groups();
    const auto last = checked_add(next_lsn_, count - 1);
    require(last < UINT64_MAX, errc::bounds, "journal LSN space exhausted");
    const auto placed = placed_bytes(txn);
    for (std::size_t slot = 0; slot < placed.size(); ++slot)
    {
        require(
            placed[slot] <= descriptor_.region_bytes - tail_[slot],
            errc::no_space,
            "journal transaction does not fit the rings"
        );
    }
    // Encode adjacent copies in one buffer per member. The store splits
    // transfers without changing group boundaries or LSN chains.
    // The buffers are sector-aligned and come from the journal's pool (7.3), so a member that submits
    // directly (io_uring) takes them on its ring, not on its helper thread (S1-12a). Padding is zero.
    const auto slots = descriptor_.replicas.members;
    std::vector<io::buffer> buffers;
    buffers.reserve(slots);
    std::vector<std::size_t> filled(slots, 0);
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        auto& b = buffers.emplace_back(buffers_.acquire(static_cast<std::size_t>(placed[slot])));
        std::ranges::fill(b.span(), std::uint8_t{0});
    }
    auto prev = prev_;
    auto copies = copies_;
    for (std::size_t g = 0; g < count; ++g)
    {
        const auto lsn = next_lsn_ + g;
        for (std::uint32_t i = 0; i < descriptor_.replicas.replicas; ++i)
        {
            const auto slot = value_or_throw(jf::replica_slot(lsn, i, descriptor_.replicas));
            const jf::group_header header{
                .flags = g + 1 == count ? jf::txn_end_flag : std::uint16_t{0},
                .incarnation = descriptor_.incarnation,
                .epoch = descriptor_.epoch,
                .lsn = lsn,
                .prev_on_member = prev[slot],
                .durable_through = durable_lsn_,
                .membership = descriptor_.membership,
                .entry_count = txn.entries(g),
                .slot = static_cast<std::uint8_t>(slot),
                .replica = static_cast<std::uint8_t>(i),
                .replica_count = static_cast<std::uint8_t>(descriptor_.replicas.replicas),
            };
            filled[slot] +=
                value_or_throw(jf::encode_group(header, txn.payload(g), buffers[slot].span().subspan(filled[slot])));
            prev[slot] = lsn;
            ++copies[slot];
        }
    }
    std::vector<checkpoint_store::member_write> writes;
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        if (buffers[slot].size() != 0)
        {
            writes.push_back({.member = slot, .offset = region_offset_ + tail_[slot], .bytes = buffers[slot].span()});
        }
    }
    try
    {
        if (barrier)
        {
            barrier();
        }
        store.write_auxiliary_fua(writes);
    }
    catch (...)
    {
        poisoned_ = true;
        store.poison();
        throw;
    }
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        tail_[slot] += placed[slot];
        buffers_.release(std::move(buffers[slot]));
    }
    prev_ = std::move(prev);
    copies_ = std::move(copies);
    next_lsn_ = last + 1;
    durable_lsn_ = last;
}

jf::journal_descriptor journal::next_epoch(std::uint64_t epoch, std::uint64_t membership) const
{
    auto next = descriptor_;
    next.epoch = epoch;
    next.membership = membership;
    next.next_lsn = next_lsn_;
    return next;
}

void journal::restart_epoch(const jf::journal_descriptor& next)
{
    require(!poisoned_, errc::io, "the journal is poisoned by an earlier failure");
    value_or_throw(jf::validate(next));
    require(
        next.incarnation == descriptor_.incarnation && next.region_bytes == descriptor_.region_bytes
            && same_placement(next.replicas, descriptor_.replicas),
        errc::invalid,
        "a new journal epoch must keep the incarnation, region and placement"
    );
    require(next.epoch > descriptor_.epoch, errc::invalid, "journal epochs must increase");
    require(next.next_lsn >= next_lsn_, errc::invalid, "journal LSNs must not go back");
    descriptor_ = next;
    start_epoch();
}

void journal::scrub(const checkpoint_store& store, std::size_t cache_bytes) const
{
    require(!poisoned_, errc::io, "the journal is poisoned by an earlier failure");
    journal_reader reader(store, descriptor_, region_offset_, cache_bytes);
    const auto found = reader.recover();
    for (std::size_t slot = 0; slot < found.members.size(); ++slot)
    {
        const auto& m = found.members[slot];
        require(!m.unavailable, errc::unavailable, "journal scrub cannot read a member");
        require(
            m.scan.records == copies_[slot] && m.damaged == 0 && m.scan.resyncs == 0
                && m.scan.end_offset == tail_[slot],
            errc::corrupt,
            "journal scrub found a missing, damaged or unchained copy"
        );
    }
    require(
        !found.merged.loss && found.merged.end_lsn == next_lsn_ && found.merged.stop_lsn == next_lsn_,
        errc::corrupt,
        "journal scrub found a different log than was committed"
    );
    for (const auto& g : found.groups)
    {
        require(g.copy_count == descriptor_.replicas.replicas, errc::corrupt, "journal scrub found a failing copy");
    }
}

// --- journal_reader -------------------------------------------------------------------------------------

struct journal_reader::member_cache
{
    bool unavailable = false;
    std::vector<byte_buffer> retained; // by chunk index below retained_chunks_; empty until read
    std::vector<std::uint8_t> bad;     // by chunk index: the chunk cannot be read whole
    byte_buffer stream;
    std::uint64_t stream_index = UINT64_MAX;
};

journal_reader::journal_reader(
    const checkpoint_store& store,
    const jf::journal_descriptor& descriptor,
    std::uint64_t region_offset,
    std::size_t cache_bytes
)
    : store_(&store)
    , descriptor_(descriptor)
    , region_offset_(region_offset)
{
    value_or_throw(jf::validate(descriptor));
    require(region_offset % journal_chunk_bytes == 0, errc::invalid, "journal region is not 1 MiB aligned");
    chunk_bytes_ = std::min(journal_chunk_bytes, descriptor.region_bytes);
    const auto slots = descriptor.replicas.members;
    retained_chunks_ = static_cast<std::size_t>(cache_bytes / (std::uint64_t{slots} * chunk_bytes_));
    members_.resize(slots);
    for (auto& m : members_)
    {
        m.bad.assign(static_cast<std::size_t>((descriptor.region_bytes + chunk_bytes_ - 1) / chunk_bytes_), 0);
    }
}

journal_reader::~journal_reader() = default;

jf::group_source journal_reader::source()
{
    return {.read = read_callback, .context = this};
}

status journal_reader::read_callback(
    void* context,
    std::uint32_t member,
    std::uint64_t offset,
    std::span<std::uint8_t> out
)
{
    return static_cast<journal_reader*>(context)->read(member, offset, out);
}

void journal_reader::rethrow()
{
    if (failure_)
    {
        auto failure = std::exchange(failure_, nullptr);
        std::rethrow_exception(failure);
    }
}

// Device reads never throw out of the codec's callbacks: unreadable bytes become errc::io or
// errc::unavailable, and any other failure is kept for rethrow() and stops the codec.
result<std::span<const std::uint8_t>> journal_reader::chunk(std::uint32_t member, std::uint64_t index)
{
    auto& m = members_[member];
    if (m.bad[index] != 0)
    {
        return fail(errc::io, "journal chunk is unreadable");
    }
    const bool retain = index < retained_chunks_;
    if (retain && index < m.retained.size() && !m.retained[index].empty())
    {
        return std::span<const std::uint8_t>(m.retained[index]);
    }
    if (!retain && m.stream_index == index)
    {
        return std::span<const std::uint8_t>(m.stream);
    }
    const auto begin = index * chunk_bytes_;
    const auto length = static_cast<std::size_t>(std::min(chunk_bytes_, descriptor_.region_bytes - begin));
    // Everything that can allocate or throw stays inside the try: this runs under the codec's noexcept
    // callbacks.
    try
    {
        auto bytes = store_->read_auxiliary(member, region_offset_ + begin, length);
        ++counters_.reads;
        counters_.bytes += length;
        if (retain)
        {
            if (m.retained.size() <= index)
            {
                m.retained.resize(static_cast<std::size_t>(index) + 1);
            }
            m.retained[index] = std::move(bytes);
            return std::span<const std::uint8_t>(m.retained[index]);
        }
        m.stream = std::move(bytes);
        m.stream_index = index;
        return std::span<const std::uint8_t>(m.stream);
    }
    catch (const error& e)
    {
        if (e.code == errc::unavailable)
        {
            m.unavailable = true;
            return fail(errc::unavailable, "journal member is unavailable");
        }
        if (e.code == errc::io)
        {
            m.bad[index] = 1;
            return fail(errc::io, "journal chunk is unreadable");
        }
        failure_ = std::current_exception();
        return fail(errc::invalid, "journal read failed");
    }
    catch (...)
    {
        failure_ = std::current_exception();
        return fail(errc::invalid, "journal read failed");
    }
}

status journal_reader::direct_read(std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out)
{
    try
    {
        const auto bytes = store_->read_auxiliary(member, region_offset_ + offset, out.size());
        ++counters_.reads;
        counters_.bytes += out.size();
        std::ranges::copy(bytes, out.begin());
        note_header(member, offset, out);
        return {};
    }
    catch (const error& e)
    {
        if (e.code == errc::unavailable)
        {
            members_[member].unavailable = true;
            return fail(errc::unavailable, "journal member is unavailable");
        }
        if (e.code == errc::io)
        {
            return fail(errc::io, "journal blocks are unreadable");
        }
        failure_ = std::current_exception();
        return fail(errc::invalid, "journal read failed");
    }
    catch (...)
    {
        failure_ = std::current_exception();
        return fail(errc::invalid, "journal read failed");
    }
}

status journal_reader::read(std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out)
{
    if (member >= members_.size() || offset > descriptor_.region_bytes
        || out.size() > descriptor_.region_bytes - offset)
    {
        return fail(errc::bounds, "journal read outside the region");
    }
    if (members_[member].unavailable)
    {
        return fail(errc::unavailable, "journal member is unavailable");
    }
    std::size_t done = 0;
    while (done < out.size())
    {
        const auto at = offset + done;
        const auto index = at / chunk_bytes_;
        auto bytes = chunk(member, index);
        if (!bytes)
        {
            // A chunk with an unreadable block: read just the requested range, so the error stays with
            // the groups that touch the block.
            return bytes.code() == errc::io ? direct_read(member, offset, out) : status(bytes.error());
        }
        const auto within = static_cast<std::size_t>(at - index * chunk_bytes_);
        const auto n = std::min(out.size() - done, bytes->size() - within);
        std::memcpy(out.data() + done, bytes->data() + within, n);
        done += n;
    }
    note_header(member, offset, out);
    return {};
}

// Every verified header of this epoch the reader sees, accepted by the scan or not, raises the LSN
// the next epoch starts at.
void journal_reader::note_header(std::uint32_t member, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    if (offset % jf::block_bytes != 0 || bytes.size() < jf::header_bytes)
    {
        return;
    }
    if (auto header = jf::decode_header(bytes); header && jf::check_header(*header, descriptor_, member))
    {
        highest_lsn_ = std::max(highest_lsn_, header->lsn);
    }
}

journal_recovery journal_reader::recover()
{
    const auto slots = descriptor_.replicas.members;
    journal_recovery found;
    std::vector<std::vector<jf::scan_record>> records(slots);
    // The two group_max_bytes scratches: the scans use the first, the merge both. The codec reads every
    // byte it looks at into them first, so they are left uninitialized; every assembly runs this, and
    // filling 2 MiB is a large part of recovering an empty log.
    const std::size_t group_max = descriptor_.group_max_bytes;
    const auto scratch = std::make_unique_for_overwrite<std::uint8_t[]>(2 * group_max);
    const std::span<std::uint8_t> scratch_a(scratch.get(), group_max);
    const std::span<std::uint8_t> scratch_b(scratch.get() + group_max, group_max);
    {
        // Every group takes at least 4 KiB, so a scan never yields more records than this.
        std::vector<jf::scan_record> buffer(static_cast<std::size_t>(descriptor_.region_bytes / jf::block_bytes));
        for (std::uint32_t slot = 0; slot < slots; ++slot)
        {
            auto scanned = jf::scan_member(descriptor_, slot, slot, source(), scratch_a, buffer);
            rethrow();
            const auto scan = value_or_throw(scanned);
            const auto accepted = std::span(buffer).first(scan.records);
            records[slot].assign(accepted.begin(), accepted.end());
            found.members.push_back(
                {.scan = scan,
                 .damaged = static_cast<std::size_t>(
                     std::ranges::count_if(accepted, [](const auto& r) { return r.how == jf::acceptance::damaged; })
                 ),
                 .unavailable = members_[slot].unavailable,
                 .last_lsn = accepted.empty() ? descriptor_.next_lsn - 1 : accepted.back().lsn}
            );
        }
    }
    // The merge stops at the first LSN without an undamaged copy, so it needs room for exactly the run
    // of such LSNs from next_lsn on.
    std::vector<std::size_t> cursor(slots, 0);
    std::size_t present = 0;
    for (auto lsn = descriptor_.next_lsn;; ++lsn)
    {
        bool found_copy = false;
        for (std::uint32_t slot = 0; slot < slots; ++slot)
        {
            const auto& r = records[slot];
            auto& c = cursor[slot];
            while (c < r.size() && r[c].lsn < lsn)
            {
                ++c;
            }
            found_copy |= c < r.size() && r[c].lsn == lsn && r[c].how != jf::acceptance::damaged;
        }
        if (!found_copy)
        {
            break;
        }
        ++present;
    }
    std::vector<jf::member_scan> scans;
    scans.reserve(slots);
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        scans.push_back(
            {.member = slot,
             .slot = slot,
             .records = records[slot],
             .durable_through = found.members[slot].scan.durable_through}
        );
    }
    found.groups.resize(present);
    auto merged = jf::merge(descriptor_, scans, source(), scratch_a, scratch_b, found.groups);
    rethrow();
    found.merged = value_or_throw(merged);
    found.groups.resize(found.merged.groups);
    // One past every LSN this epoch may have used: the merged log, every accepted record, the
    // durable evidence and every verified header seen, rejected resync candidates included.
    auto highest = std::max({found.merged.end_lsn - 1, found.merged.durable_through, highest_lsn_});
    for (const auto& m : found.members)
    {
        highest = std::max(highest, m.last_lsn);
    }
    found.next_free_lsn = checked_add(highest, 1);
    return found;
}

std::span<const std::uint8_t> journal_reader::payload(const jf::merged_group& group, std::span<std::uint8_t> scratch)
{
    require(scratch.size() >= descriptor_.group_max_bytes, errc::bounds, "journal payload scratch is too small");
    require(
        jf::group_bytes(group.payload_bytes) <= descriptor_.group_max_bytes,
        errc::invalid,
        "merged journal group exceeds group_max_bytes"
    );
    const auto size = static_cast<std::size_t>(jf::group_bytes(group.payload_bytes));
    for (std::size_t i = 0; i < group.copy_count && i < group.copies.size(); ++i)
    {
        const auto& copy = group.copies[i];
        auto bytes = scratch.first(size);
        auto read = this->read(copy.member, copy.offset, bytes);
        rethrow();
        if (!read)
        {
            if (unreadable(read))
            {
                continue;
            }
            value_or_throw(read);
        }
        auto header = jf::decode_header(bytes);
        if (!header || !jf::check_header(*header, descriptor_, copy.member) || header->lsn != group.lsn
            || header->payload_bytes != group.payload_bytes || header->payload_crc != group.payload_crc
            || header->entry_count != group.entry_count || header->flags != group.flags)
        {
            continue;
        }
        auto payload = bytes.subspan(jf::header_bytes, group.payload_bytes);
        if (crc32c(payload) == group.payload_crc)
        {
            return payload;
        }
    }
    throw error(errc::corrupt, "no copy of a merged journal group verifies");
}
} // namespace tau::shora
