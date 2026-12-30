#include "history.hpp"

#include <algorithm>
#include <bit>

namespace tau::shora
{
namespace
{
constexpr std::uint8_t sample_tag = 8, data_tag = 9, hole_tag = 10, file_tag = 11, dir_tag = 12, detail_tag = 13,
                       name_tag = 14, keep_tag = 15, member_file = 16, member_dir = 17;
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

std::size_t shora_fs::catalogue::image::slots() const
{
    return 2 + extra(info.name.size());
}

void shora_fs::catalogue::encode(encoder& e) const
{
    e.u64(kept_bytes);
    e.u32(kept_crc);
    e.u32(cached);
    e.u32(policy.slots);
    e.u64(policy.period_ns);
    e.u64(std::bit_cast<std::uint64_t>(sampled));
    e.u8(changed);
    e.u32(recorded_slots);
    for (auto list : {cuts, images, undos, descriptors})
    {
        e.u32(list.head);
        e.u32(list.count);
    }
}

void shora_fs::load_history(decoder& d)
{
    catalogue_ = std::make_unique<catalogue>();
    auto& c = *catalogue_;
    c.payload.resize(streams_.size());
    c.kept_bytes = d.u64();
    c.kept_crc = d.u32();
    c.cached = d.u32();
    c.policy = {d.u32(), d.u64()};
    c.sampled = std::bit_cast<std::int64_t>(d.u64());
    const auto dirty = d.u8();
    c.changed = dirty != 0;
    c.recorded_slots = d.u32();
    c.cuts = {d.u32(), d.u32()};
    c.images = {d.u32(), d.u32()};
    c.undos = {d.u32(), d.u32()};
    c.descriptors = {d.u32(), d.u32()};
    require(
        dirty <= 1 && next_ - 1 <= transaction_ && c.policy.period_ns && c.policy.period_ns <= INT64_MAX
            && c.policy.slots && c.policy.slots <= limit_ && c.cached <= c.policy.slots && c.recorded_slots <= high_
            && c.cuts.count + 2ULL * c.images.count + c.undos.count <= c.recorded_slots,
        errc::corrupt,
        "invalid history context"
    );
}

bool shora_fs::history_delta::store(edit& tx)
{
    // Evict logically first. Retire a bounded number of unselected
    // records per request, plus any slots actually needed for this edit.
    std::size_t added = points.size();
    std::size_t protected_count = 0;
    std::size_t needed = points.size() + keeps.size();
    for (const auto& [key, i] : prior)
    {
        expires.emplace(i.link.last, false, key);
        added += i.slots();
        needed += i.slots();
    }
    for (const auto& [key, u] : records)
    {
        needed += u.link.slot == none;
        if (u.protect_on_insert)
        {
            ++protected_count;
            pins.insert(key);
            protect(u, true);
        }
        else
        {
            expires.emplace(u.link.last, true, key);
            ++added;
        }
    }
    // Index incoming records once, even when the edit evicts many
    // points. Administrative changes can also enqueue old, released pins.
    auto discard = [&]
    {
        while (!administrative() && !expires.empty() && std::get<0>(*expires.begin()) <= through)
        {
            const auto [cut, data, key] = *expires.begin();
            expires.erase(expires.begin());
            if (!data)
            {
                const auto slots = prior.at(key).slots();
                added -= slots;
                needed -= slots;
                prior.erase(key);
                continue;
            }
            --added;
            const auto slot = records.at(key).link.slot;
            if (slot == none)
            {
                --needed;
            }
            else
            {
                tx.released.push_back(slot);
            }
            records.erase(key);
        }
    };
    if (through)
    {
        discard();
    }
    while (cached + added > policy.slots || needed > tx.remaining + tx.released.size() + tx.fs.limit_ - tx.high)
    {
        if (cached + added <= policy.slots && prune(tx))
        {
            continue;
        }
        require(evict(tx), errc::no_space, "history arena full");
        discard();
    }
    // A dispersed undo or even optional pruning can overflow an
    // otherwise admissible live batch. Keep a savepoint for just the
    // allocator and the append-only suffix of private pair changes.
    const auto start = cursor;
    const auto slots = recorded_slots;
    auto released = tx.released;
    const auto high = tx.high;
    const auto remaining = tx.remaining;
    const auto free = tx.cursor;
    const auto size = tx.changes.size();
    const bool prepared = !records.empty() && records.begin()->second.link.slot != none;
    for (unsigned count = 0; count < 32 && !administrative() && !relocating && prune(tx); ++count)
    {
    }
    auto fits = [&]
    {
        link_lists(tx);
        return tx.fs.array_.index_batch_fits(tx.fs.index_, tx.changes);
    };
    if (!fits())
    {
        if (administrative() || relocating || !points.empty() || (!added && cursor == start))
        {
            return false;
        }
        while (cursor != start)
        {
            const auto& [cut, data, key] = *--cursor;
            (data ? drop_undos : drop_images).erase(key);
        }
        recorded_slots = slots;
        patches.clear();
        tx.released = std::move(released);
        tx.high = high;
        tx.remaining = remaining;
        tx.cursor = free;
        while (tx.changes.size() > size)
        {
            tx.modified.erase(static_cast<std::uint32_t>(tx.changes.back().key / 2));
            tx.changes.pop_back();
        }
        if (!prepared)
        {
            for (auto& [key, u] : records)
            {
                u.link = {none, none, none, u.link.last};
            }
        }
        if (added)
        {
            while (evict(tx))
            {
            }
            discard();
        }
        if (!fits())
        {
            return false;
        }
    }
    cached += added;
    recorded_slots += added + protected_count;
    for (const auto& [key, i] : prior)
    {
        by_inode.emplace(i.info.ino, i.death);
        sampled_files.add(i.info, i.link.last, &old.sampled_files);
    }
    for (const auto& [key, u] : records)
    {
        displaced.update(u, true);
    }
    return true;
}

void shora_fs::history_delta::link_lists(edit& tx)
{
    // Coalesce adjacent unlinks. Only surviving neighbours and the old
    // tail can change. Prepare their new links without editing the graph.
    auto splice = [&](chain& list, auto& current, auto& additions, const auto& removed, auto write)
    {
        using order = std::remove_reference_t<decltype(current)>::key_type;
        std::map<order, links> dirty;
        auto front = current.begin();
        list.count = static_cast<std::uint32_t>(current.size() - removed.size() + additions.size());
        for (auto it = removed.begin(); it != removed.end();)
        {
            auto start = current.find(*it);
            auto end = std::next(start);
            ++it;
            while (it != removed.end() && end != current.end() && end->first == *it)
            {
                ++end;
                ++it;
            }
            auto prev = none;
            if (start == current.begin())
            {
                front = end;
            }
            else
            {
                auto left = std::prev(start);
                prev = left->second.link.slot;
                dirty.try_emplace(left->first, left->second.link).first->second.next =
                    end == current.end() ? none : end->second.link.slot;
            }
            if (end != current.end())
            {
                dirty.try_emplace(end->first, end->second.link).first->second.prev = prev;
            }
        }
        auto tail = current.end();
        while (tail != front && removed.contains(std::prev(tail)->first))
        {
            --tail;
        }
        for (auto& [key, entry] : additions)
        {
            if (entry.link.slot == none)
            {
                entry.link.slot = tx.allocate();
            }
        }
        list.head = front != current.end() ? front->second.link.slot
                    : additions.empty()    ? none
                                           : additions.begin()->second.link.slot;
        auto prev = none;
        if (!additions.empty() && front != current.end())
        {
            auto last = std::prev(tail);
            prev = last->second.link.slot;
            dirty.try_emplace(last->first, last->second.link).first->second.next = additions.begin()->second.link.slot;
        }
        for (auto it = additions.begin(); it != additions.end(); ++it)
        {
            auto& entry = it->second;
            auto next = std::next(it);
            const auto after = next == additions.end() ? none : next->second.link.slot;
            if (entry.link.prev != prev || entry.link.next != after || entry.link.prev == none)
            {
                const auto original = entry.link;
                entry.link.prev = prev;
                entry.link.next = after;
                write(entry);
                patches.emplace_back(&entry.link, entry.link);
                entry.link = original;
            }
            prev = entry.link.slot;
        }
        for (auto& [key, link] : dirty)
        {
            auto& before = current.at(key);
            patches.emplace_back(&before.link, link);
            auto copy = before;
            copy.link = link;
            write(copy);
        }
        tx.fs.counters_.history_splices += dirty.size() + additions.size() + removed.size();
    };
    std::set<std::uint64_t> removed;
    for (auto it = old.points.begin(); it != old.points.end() && it->first <= through; ++it)
    {
        removed.insert(it->first);
    }
    splice(
        cuts,
        old.points,
        points,
        removed,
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
    splice(images, old.prior, prior, drop_images, [&](image& i) { put_member(tx, i, false); });
    splice(descriptors, old.keeps, keeps, released_keeps, [&](const hold& k) { put_keep(tx, k); });
    splice(undos, old.records, records, drop_undos, [&](const undo& u) { put_undo(tx, u); });
}

void shora_fs::history_delta::commit(shora_fs& fs) noexcept
{
    for (auto& [where, link] : patches)
    {
        *where = link;
    }
    old.points.erase(old.points.begin(), old.points.upper_bound(through));
    old.expires.erase(old.expires.begin(), cursor);
    for (auto key : drop_images)
    {
        const auto& i = old.prior.at(key);
        old.by_inode.erase({i.info.ino, i.death});
        old.sampled_files.remove(i.info, i.link.last);
        old.prior.erase(key);
    }
    for (auto key : drop_undos)
    {
        const auto& u = old.records.at(key);
        old.account(fs, u, false);
        old.displaced.update(u, false);
        old.records.erase(key);
    }
    for (const auto& [key, i] : prior)
    {
        old.points.at(i.link.last).weight += i.slots();
    }
    for (const auto& [key, u] : records)
    {
        if (!u.protect_on_insert)
        {
            ++old.points.at(u.link.last).weight;
        }
        old.account(fs, u, true);
    }
    install_keeps(fs);
    old.sampled_files.install(sampled_files);
    old.by_inode.merge(by_inode);
    old.displaced.blocks.merge(displaced.blocks);
    old.displaced.edges.merge(displaced.edges);
    old.expires.merge(expires);
    old.points.merge(points);
    old.prior.merge(prior);
    old.records.merge(records);
    old.recorded_slots = recorded_slots;
    old.cached = cached;
    old.cuts = cuts;
    old.images = images;
    old.undos = undos;
    old.sampled = sampled;
    old.changed = changed;
}

void shora_fs::catalogue::put_member(edit& tx, image& i, bool manifest)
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
    e.u8(manifest ? (f.directory ? member_dir : member_file) : (f.directory ? dir_tag : file_tag));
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

void shora_fs::catalogue::put_keep(edit& tx, const hold& k)
{
    encoder e;
    e.u8(keep_tag);
    e.u64(k.info.id);
    e.u64(k.info.point);
    e.u64(k.info.ino);
    e.u64(std::bit_cast<std::uint64_t>(k.info.time_ns));
    e.u8(k.info.directory);
    e.u32(k.members.begin()->second.link.slot);
    e.u32(static_cast<std::uint32_t>(k.members.size()));
    e.u32(k.link.prev);
    e.u32(k.link.next);
    e.u32(k.digest());
    tx.put(k.link.slot, std::move(e));
}

void shora_fs::history_delta::manifest(edit& tx, hold& k)
{
    auto& fs = tx.fs;
    for (auto& [ino, i] : k.members)
    {
        i.link.slot = tx.allocate();
        recorded_slots += i.slots();
    }
    ++recorded_slots;
    for (auto it = k.members.begin(); it != k.members.end(); ++it)
    {
        auto& i = it->second;
        i.link.prev = it == k.members.begin() ? none : std::prev(it)->second.link.slot;
        i.link.next = std::next(it) == k.members.end() ? none : std::next(it)->second.link.slot;
        put_member(tx, i, true);
    }
    if (k.info.id == fs.transaction_ + 1)
    {
        return;
    }
    // Only initially free pairs can be prepared. Sort by key so even
    // the first interrupted prefix leaves a dense high water mark.
    require(!through && drop_images.empty() && drop_undos.empty(), errc::corrupt, "manifest reused a live slot");
    std::ranges::sort(tx.changes, {}, &change::key);
    const auto live = static_cast<std::uint32_t>(fs.high_ - fs.free_.size());
    fs.free_.prepare(tx.high);
    auto changes = std::span(tx.changes);
    while (!changes.empty())
    {
        const auto batch = changes.first(std::min<std::size_t>(changes.size(), 256));
        const auto high = std::max(fs.high_, static_cast<std::uint32_t>(batch.back().key / 2 + 1));
        auto header = fs.context(4, fs.next_, fs.head_, high, live, {}, fs.catalogue_.get());
        require(fs.array_.index_batch_fits(fs.index_, batch), errc::no_space, "manifest batch too large");
        fs.array_.test_point("history.before");
        fs.array_.index_apply(fs.volume_, fs.index_, batch, header, fs.lease_);
        fs.array_.test_point("history.after");
        ++fs.transaction_;
        while (fs.high_ < high)
        {
            fs.free_.release(fs.high_++);
        }
        changes = changes.subspan(batch.size());
    }
    fs.array_.flush();
    for (std::size_t j = 0; j < tx.changes.size(); j += 2)
    {
        const auto& first = tx.changes[j];
        const auto& second = tx.changes[j + 1];
        if (!first.value || !second.value)
        {
            throw error(errc::corrupt, "missing prepared pair");
        }
        const auto raw = fs.read_slot(static_cast<std::uint32_t>(first.key / 2));
        require(
            std::ranges::equal(std::span(raw).first(32), *first.value)
                && std::ranges::equal(std::span(raw).subspan(32), std::span(*second.value).first(28)),
            errc::corrupt,
            "prepared manifest mismatch"
        );
    }
    tx.changes.clear();
    tx.modified.clear();
    require(k.info.id == fs.transaction_ + 1, errc::corrupt, "bad manifest transaction");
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
void shora_fs::history_delta::prepare(edit& tx)
{
    constexpr std::size_t batch_size = 128;
    auto& fs = tx.fs;
    const auto count = records.size();
    if (count <= 2 * batch_size || (old.keeps.empty() && count > policy.slots)
        || count > tx.remaining + fs.limit_ - tx.high)
    {
        return;
    }
    require(
        tx.released.empty() && tx.high == fs.high_ && tx.remaining == fs.free_.size(),
        errc::corrupt,
        "late history preparation"
    );
    // Recycled pairs can be spread over the whole index. Keep each
    // batch in four adjacent radix leaves under a single parent, even
    // in the smallest arena. Count batches before fixing the death.
    std::size_t batches = 0;
    std::size_t group = SIZE_MAX;
    for (auto& [key, u] : records)
    {
        u.link.slot = tx.allocate();
        const auto next = u.link.slot / batch_size;
        batches += next != group;
        group = next;
    }
    const auto death = checked_add(fs.transaction_, 1 + batches);
    auto rekey = [&](auto& entries)
    {
        for (auto it = entries.begin(); it != entries.end() && it->first.first < death;)
        {
            auto node = entries.extract(it++);
            node.mapped().death = node.key().first = death;
            entries.insert(std::move(node));
        }
    };
    rekey(prior);
    rekey(records);
    const auto live = static_cast<std::uint32_t>(fs.high_ - fs.free_.size());
    fs.free_.prepare(tx.high);
    edit batch(fs);
    batch.high = tx.high;
    for (auto it = records.begin(); it != records.end();)
    {
        batch.changes.clear();
        batch.modified.clear();
        auto high = fs.high_;
        const auto first = it->second.link.slot / batch_size;
        for (; it != records.end() && it->second.link.slot / batch_size == first; ++it)
        {
            auto& u = it->second;
            u.link.prev = it == records.begin() ? none : std::prev(it)->second.link.slot;
            u.link.next = std::next(it) == records.end() ? none : std::next(it)->second.link.slot;
            put_undo(batch, u);
            require(u.link.slot <= high, errc::corrupt, "gap in prepared history");
            high += u.link.slot == high;
        }
        auto header = fs.context(4, fs.next_, fs.head_, high, live, {}, fs.catalogue_.get());
        require(fs.array_.index_batch_fits(fs.index_, batch.changes), errc::no_space, "undo batch too large");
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

void shora_fs::check_history(const std::function<void(std::uint32_t)>& mark, tree_claims& claims, bool verify_data)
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
            const auto previous = c.points.empty() ? 1 : c.points.rbegin()->second.info.id;
            const auto watermark = c.points.empty() ? 2 : c.points.rbegin()->second.high;
            require(
                info.id > previous && info.id <= transaction_ && high >= watermark && high <= next_
                    && high - watermark < info.id - previous && next_ - high <= transaction_ - info.id,
                errc::corrupt,
                "bad point order or watermark"
            );
            c.points.emplace(info.id, catalogue::point{info, high, link});
            return link;
        }
    );
    std::size_t total = c.cuts.count + c.undos.count + c.descriptors.count;
    auto decode_image = [&](decoder& d, std::uint32_t slot, bool manifest)
    {
        const auto tag = d.u8();
        require(
            manifest ? tag == member_file || tag == member_dir : tag == file_tag || tag == dir_tag,
            errc::corrupt,
            "invalid history image tag"
        );
        file f{d.u64(), d.u64(), {}, d.u64(), tag == dir_tag || tag == member_dir};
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
        total += 2 + extra(f.name.size());
        return catalogue::image{std::move(f), death, link, names};
    };
    list(
        c.descriptors,
        [&](decoder& d, std::uint32_t slot)
        {
            require(d.u8() == keep_tag, errc::corrupt, "bad keep descriptor tag");
            history_keep info{d.u64(), d.u64(), d.u64(), std::bit_cast<std::int64_t>(d.u64()), false};
            const auto type = d.u8();
            info.directory = type != 0;
            const catalogue::chain members{d.u32(), d.u32()};
            catalogue::links link{slot, d.u32(), d.u32()};
            const auto crc = d.u32();
            finish_slot(d);
            require(
                type <= 1 && info.point > 1 && info.point <= info.id && info.id <= transaction_
                    && !c.points.contains(info.id) && (c.keeps.empty() || c.keeps.rbegin()->first < info.id)
                    && (info.id == info.point || !c.keeps.contains(info.point))
                    && (!c.points.contains(info.point) || c.points.at(info.point).info.time_ns == info.time_ns),
                errc::corrupt,
                "invalid keep identity"
            );
            auto& k = c.keeps[info.id];
            k.info = info;
            k.link = link;
            list(
                members,
                [&](decoder& part, std::uint32_t owner)
                {
                    auto entry = decode_image(part, owner, true);
                    require(
                        k.members.empty() || k.members.rbegin()->first < entry.info.ino,
                        errc::corrupt,
                        "unordered manifest"
                    );
                    const auto member = entry.link;
                    k.members.emplace(entry.info.ino, std::move(entry));
                    return member;
                }
            );
            require(k.digest() == crc, errc::corrupt, "bad keep manifest checksum");
            return link;
        }
    );
    list(
        c.images,
        [&](decoder& d, std::uint32_t slot)
        {
            auto entry = decode_image(d, slot, false);
            const catalogue::stamp key{entry.death, entry.info.ino};
            require(c.prior.empty() || c.prior.rbegin()->first < key, errc::corrupt, "unordered history images");
            const auto link = entry.link;
            c.prior.emplace(key, std::move(entry));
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
                }
                else if (scan_)
                {
                    ++scan_->report.stale_records;
                }
            }
            const catalogue::stamp key{death, run.offset};
            require(c.records.empty() || c.records.rbegin()->first < key, errc::corrupt, "unordered undo");
            c.records.emplace(key, catalogue::undo{ino, death, std::move(run), tag == hole_tag, link});
            return link;
        }
    );
    require(c.recorded_slots == total, errc::corrupt, "history slot count mismatch");
    c.validate(*this);
    counters_.kept_history = c.kept_bytes;
    for (const auto& [key, u] : c.records)
    {
        if (u.hole)
        {
            continue;
        }
        const bool held = c.pins.contains(key);
        if (held)
        {
            validate_extent(u.run, array_.report_volume_zone(volume_, u.run.lba / zone_length_));
            live_[u.run.lba / zone_length_] += u.run.physical() / array_.block_size();
        }
        // Mounts validate ownership and pins above. History reads verify
        // each selected run, including unchanged ranges from the live tree.
        if (verify_data)
        {
            byte_buffer bytes;
            auto failure = history_payload(u.run, bytes);
            require(!held || !failure, errc::corrupt, "unavailable kept data");
            if (failure && *failure != history_gap::cause::reset && scan_)
            {
                ++scan_->report.unreadable_records;
            }
        }
    }
    if (scan_)
    {
        auto& report = scan_->report;
        report.kept_history = c.kept_bytes;
        report.keeps = c.keeps.size();
        report.history_slots = total;
        report.points = c.points.size();
        report.images = c.prior.size();
        report.undos = c.records.size();
    }
}
} // namespace tau::shora
