#include "history.hpp"

#include <algorithm>
#include <bit>

namespace tau::shora
{
namespace
{
constexpr std::uint8_t sample_tag = 8, data_tag = 9, hole_tag = 10, file_tag = 11, dir_tag = 12, detail_tag = 13,
                       name_tag = 14;
// 15 and 16 are reserved for keep descriptors and manifest entries.
constexpr unsigned short_name = 14;

std::size_t extra(std::size_t length)
{
    return length <= 22 ? 0 : (length - 22 + 46) / 47;
}

void put_text(encoder& e, std::string_view text)
{
    for (char c : text)
    {
        e.u8(c);
    }
}

void get_text(decoder& d, std::string& text, unsigned length, unsigned count)
{
    while (text.size() < length && count--)
    {
        text += static_cast<char>(d.u8());
    }
}
} // namespace

std::size_t shora_fs::catalogue::slots() const
{
    auto total = points.size() + records.size();
    for (const auto& entry : prior)
    {
        total += 2 + extra(entry.info.name.size());
    }
    return total;
}

void shora_fs::catalogue::encode(encoder& e) const
{
    e.u32(policy.slots);
    e.u64(policy.period_ns);
    e.u64(std::bit_cast<std::uint64_t>(sampled));
    e.u8(changed);
    e.u32(static_cast<std::uint32_t>(slots()));
    const auto list = [&](const auto& entries)
    {
        e.u32(entries.empty() ? none : entries.front().link.slot);
        e.u32(static_cast<std::uint32_t>(entries.size()));
    };
    list(points);
    list(prior);
    list(records);
    e.u32(none);
    e.u32(0);
}

void shora_fs::load_history(decoder& d)
{
    catalogue_ = std::make_unique<catalogue>();
    auto& c = *catalogue_;
    c.policy = {d.u32(), d.u64()};
    c.sampled = std::bit_cast<std::int64_t>(d.u64());
    const auto dirty = d.u8();
    c.changed = dirty != 0;
    c.recorded_slots = d.u32();
    c.cuts = {d.u32(), d.u32()};
    c.images = {d.u32(), d.u32()};
    c.undos = {d.u32(), d.u32()};
    require(d.u32() == none && !d.u32(), errc::unsupported, "history keeps are unsupported");
    require(
        dirty <= 1 && next_ - 1 <= transaction_ && c.policy.period_ns && c.policy.period_ns <= INT64_MAX
            && c.policy.slots && c.policy.slots <= limit_ && c.recorded_slots <= c.policy.slots
            && c.recorded_slots <= high_ && c.cuts.count + 2ULL * c.images.count + c.undos.count <= c.recorded_slots,
        errc::corrupt,
        "invalid history context"
    );
}

void shora_fs::catalogue::store(edit& tx)
{
    // Allocate private records last. Never evict a fraction of a view.
    auto needed = [&]
    {
        std::size_t n = 0;
        for (const auto& p : points)
        {
            n += p.link.slot == none;
        }
        for (const auto& u : records)
        {
            n += u.link.slot == none;
        }
        for (const auto& i : prior)
        {
            if (i.link.slot == none)
            {
                n += 2 + extra(i.info.name.size());
            }
        }
        return n;
    };
    while (slots() > policy.slots || needed() > tx.remaining + tx.released.size() + tx.fs.limit_ - tx.high)
    {
        require(evict(tx), errc::no_space, "history arena full");
    }

    // Only the new pairs and the neighbours of a splice need writing.
    auto store_list = [&](auto& entries, auto write)
    {
        std::size_t existing = 0;
        for (auto& entry : entries)
        {
            if (entry.link.slot == none)
            {
                entry.link.slot = tx.allocate();
            }
            else
            {
                ++existing;
            }
        }
        for (std::size_t i = 0; i < entries.size(); ++i)
        {
            auto& entry = entries[i];
            auto& link = entry.link;
            const auto prev = i ? entries[i - 1].link.slot : none;
            const auto next = i + 1 < entries.size() ? entries[i + 1].link.slot : none;
            if (link.prev != prev || link.next != next || i >= existing)
            {
                link.prev = prev;
                link.next = next;
                write(entry);
            }
        }
    };
    store_list(
        points,
        [&](const point& p)
        {
            encoder e;
            e.u8(sample_tag);
            e.u64(p.info.id);
            e.u64(std::bit_cast<std::uint64_t>(p.info.time_ns));
            e.u64(p.high);
            e.u32(p.link.prev);
            e.u32(p.link.next);
            tx.put(p.link.slot, std::move(e));
        }
    );
    store_list(
        prior,
        [&](image& i)
        {
            const auto& f = i.info;
            const std::string_view name = f.name;
            if (i.names.attrs == none)
            {
                i.names.attrs = tx.allocate();
                auto& parts = i.names.parts;
                const auto count = extra(name.size());
                for (std::size_t j = count; j; --j)
                {
                    encoder e;
                    e.u8(name_tag);
                    e.u32(i.link.slot);
                    e.u32(j == count ? none : parts[j]);
                    e.u32(static_cast<std::uint32_t>(j));
                    put_text(e, name.substr(inline_name + (j - 1) * more_name, more_name));
                    parts[j - 1] = tx.allocate();
                    tx.put(parts[j - 1], std::move(e));
                }
                encoder detail;
                detail.u8(detail_tag);
                detail.u32(i.link.slot);
                detail.u32(parts.front());
                encode_attributes(detail, f);
                put_text(detail, name.substr(std::min<std::size_t>(name.size(), short_name), inline_name - short_name));
                tx.put(i.names.attrs, std::move(detail));
            }
            encoder e;
            e.u8(f.directory ? dir_tag : file_tag);
            e.u64(f.ino);
            e.u64(f.size);
            e.u64(f.parent);
            e.u64(i.death);
            e.u32(i.link.prev);
            e.u32(i.link.next);
            e.u32(i.names.attrs);
            e.u8(static_cast<std::uint8_t>(name.size()));
            put_text(e, name.substr(0, short_name));
            tx.put(i.link.slot, std::move(e));
        }
    );
    store_list(records, [&](const undo& u) { put_undo(tx, u); });
}

void shora_fs::catalogue::put_undo(edit& tx, const undo& u)
{
    encoder e;
    e.u8(u.hole ? hole_tag : data_tag);
    e.u64(u.ino);
    e.u64(u.run.offset);
    e.u64(u.death);
    e.u64(u.run.lba);
    e.u64(u.run.generation);
    e.u32(static_cast<std::uint32_t>(u.run.length));
    e.u32(u.run.crc);
    e.u32(u.link.prev);
    e.u32(u.link.next);
    tx.put(u.link.slot, std::move(e));
}

// A wide deletion can retire more pairs than the native overlay can
// publish at once. Borrow only previously free slots, in allocation order.
// Each prefix is unreachable with a dense high water mark and the old
// charge. Even a failed final edit leaves those pairs reusable.
void shora_fs::catalogue::prepare(edit& tx, std::size_t begin)
{
    constexpr std::size_t batch_size = 128;
    auto& fs = tx.fs;
    const auto count = records.size() - begin;
    if (count <= 2 * batch_size || count > policy.slots || count > tx.remaining + fs.limit_ - tx.high)
    {
        return;
    }
    require(
        tx.released.empty() && tx.high == fs.high_ && tx.remaining == fs.free_.size(),
        errc::corrupt,
        "late history preparation"
    );
    const auto death = checked_add(fs.transaction_, 1 + (count + batch_size - 1) / batch_size);
    for (auto& i : prior)
    {
        if (i.death > fs.transaction_)
        {
            i.death = death;
        }
    }
    for (auto& u : std::span(records).subspan(begin))
    {
        u.death = death;
        u.link.slot = tx.allocate();
    }
    const auto live = static_cast<std::uint32_t>(fs.high_ - fs.free_.size());
    fs.free_.prepare(tx.high);
    edit batch(fs);
    batch.high = tx.high;
    for (std::size_t at = begin; at < records.size(); at += batch_size)
    {
        batch.changes.clear();
        batch.modified.clear();
        auto high = fs.high_;
        const auto end = std::min(records.size(), at + batch_size);
        for (auto j = at; j < end; ++j)
        {
            auto& u = records[j];
            u.link.prev = j ? records[j - 1].link.slot : none;
            u.link.next = j + 1 == records.size() ? none : records[j + 1].link.slot;
            put_undo(batch, u);
            require(u.link.slot <= high, errc::corrupt, "gap in prepared history");
            high += u.link.slot == high;
        }
        auto header = fs.context(4, fs.next_, fs.head_, high, live, {}, fs.catalogue_.get());
        fs.array_.test_point("history.before");
        fs.array_.index_apply(fs.volume_, fs.index_, batch.changes, header, fs.lease_);
        fs.array_.test_point("history.after");
        ++fs.transaction_;
        while (fs.high_ < high)
        {
            fs.free_.release(fs.high_++);
        }
    }
    fs.array_.flush();
}

void shora_fs::check_history(const std::function<void(std::uint32_t)>& mark, tree_claims& claims)
{
    auto& c = *catalogue_;
    std::array<std::uint8_t, 60> scratch{};
    const auto record = [&](std::uint32_t slot)
    {
        mark(slot);
        scratch = read_slot(slot);
        return decoder{scratch};
    };
    const auto list = [&](catalogue::chain chain, auto decode)
    {
        auto slot = chain.head;
        auto prev = none;
        for (std::uint32_t count = 0; count < chain.count; ++count)
        {
            auto d = record(slot);
            const auto link = decode(d, slot);
            require(link.prev == prev, errc::corrupt, "broken history backlink");
            prev = slot;
            slot = link.next;
        }
        require(slot == none, errc::corrupt, "long history chain");
    };
    list(
        c.cuts,
        [&](decoder& d, std::uint32_t slot)
        {
            require(d.u8() == sample_tag, errc::corrupt, "invalid point tag");
            history_point info{d.u64(), std::bit_cast<std::int64_t>(d.u64())};
            const auto high = d.u64();
            catalogue::links link{slot, d.u32(), d.u32(), info.id};
            finish_slot(d);
            // Mkfs is transaction 1. A create advances the watermark
            // by one, and cannot share its transaction with a sample.
            const auto previous = c.points.empty() ? 1 : c.points.back().info.id;
            const auto watermark = c.points.empty() ? 2 : c.points.back().high;
            require(
                info.id > previous && info.id <= transaction_ && high >= watermark && high <= next_
                    && high - watermark < info.id - previous && next_ - high <= transaction_ - info.id,
                errc::corrupt,
                "bad point order or watermark"
            );
            c.points.push_back({info, high, link});
            return link;
        }
    );
    list(
        c.images,
        [&](decoder& d, std::uint32_t slot)
        {
            const auto tag = d.u8();
            require(tag == file_tag || tag == dir_tag, errc::corrupt, "invalid before-image tag");
            file f{d.u64(), d.u64(), {}, d.u64(), tag == dir_tag};
            const auto death = d.u64();
            catalogue::links link{slot, d.u32(), d.u32()};
            name_slots names;
            names.attrs = d.u32();
            const auto length = d.u8();
            get_text(d, f.name, length, short_name);
            finish_slot(d);
            auto detail = record(names.attrs);
            require(detail.u8() == detail_tag && detail.u32() == slot, errc::corrupt, "bad history detail");
            auto next = detail.u32();
            decode_attributes(detail, f);
            get_text(detail, f.name, length, inline_name - short_name);
            finish_slot(detail);
            std::size_t j = 0;
            while (f.name.size() < length)
            {
                names.parts.at(j++) = next;
                auto part = record(next);
                require(part.u8() == name_tag && part.u32() == slot, errc::corrupt, "bad history name");
                next = part.u32();
                require(part.u32() == j, errc::corrupt, "bad history name ordinal");
                get_text(part, f.name, length, more_name);
                finish_slot(part);
            }
            require(
                next == none && f.ino && f.ino < next_ && f.parent && f.size <= INT64_MAX && (!f.directory || !f.size)
                    && (f.ino == root ? f.directory && f.parent == root && f.name == "/" : valid_name(f.name)),
                errc::corrupt,
                "invalid historical inode"
            );
            c.prior.push_back({std::move(f), death, link, names});
            return link;
        }
    );
    list(
        c.undos,
        [&](decoder& d, std::uint32_t slot)
        {
            const auto tag = d.u8();
            require(tag == data_tag || tag == hole_tag, errc::corrupt, "invalid undo tag");
            const auto ino = d.u64();
            extent run;
            run.offset = d.u64();
            const auto death = d.u64();
            run.lba = d.u64();
            run.generation = d.u64();
            run.length = d.u32();
            run.crc = d.u32();
            catalogue::links link{slot, d.u32(), d.u32()};
            finish_slot(d);
            require(
                ino > root && ino < next_ && run.offset < INT64_MAX && run.offset % page == 0 && run.length
                    && run.length <= 8_MiB,
                errc::corrupt,
                "invalid undo range"
            );
            if (tag == hole_tag)
            {
                require(
                    !run.lba && !run.generation && !run.crc && run.length % page == 0,
                    errc::corrupt,
                    "invalid history hole"
                );
            }
            else
            {
                require(
                    run.end() <= INT64_MAX && run.lba % sectors_ == 0 && run.lba / zone_length_ < streams_.size(),
                    errc::corrupt,
                    "invalid history address"
                );
                const auto zone = array_.report_volume_zone(volume_, run.lba / zone_length_);
                const auto at = run.lba - zone.start;
                require(
                    run.generation <= zone.generation && at < zone.capacity
                        && run.physical() / array_.block_size() <= zone.capacity - at,
                    errc::corrupt,
                    "invalid history generation or capacity"
                );
                if (run.generation == zone.generation)
                {
                    claim_extent(claims, run, false);
                    if (!writable_)
                    {
                        byte_buffer bytes;
                        if (history_payload(run, bytes) && scan_)
                        {
                            ++scan_->report.unreadable_records;
                        }
                    }
                }
                else if (scan_)
                {
                    ++scan_->report.stale_records;
                }
            }
            c.records.push_back({ino, death, std::move(run), tag == hole_tag, link});
            return link;
        }
    );
    require(c.recorded_slots == c.slots(), errc::corrupt, "history slot count mismatch");
    c.validate(*this);
    if (scan_)
    {
        auto& report = scan_->report;
        report.history_slots = c.slots();
        report.points = c.points.size();
        report.images = c.prior.size();
        report.undos = c.records.size();
    }
}
} // namespace tau::shora
