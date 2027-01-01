#include "logged_state.hpp"

namespace tau::shora
{
// Reserve before admission. The current group can exceed the target
// on a small ring, but is itself bounded by max_group_bytes.
void logged_session::state::prepare_images(std::size_t count) const
{
    const auto spare = image_limit - std::min(image_limit, pending.size() + images.size());
    const auto need = std::max(count, images.size() + std::min(spare, count));
    while (images.size() < need)
    {
        images.emplace_back();
    }
}

void logged_session::state::commit_images()
{
    images.splice(images.begin(), pending);
}

// All pages in a batch lie in one segment. Use aligned reads even for
// a page starting in the middle of an item header's sector. Trust only
// the CRC already authenticated by the scan or computed before append.
void logged_session::state::fetch(std::span<const dirty* const> batch) const
{
    const auto unit = config.alignment;
    const auto first = std::get<location>(batch.front()->data).position / unit * unit;
    const auto last = std::get<location>(batch.back()->data).position + page;
    const auto length = (last - first + unit - 1) / unit * unit;
    for (const auto& log : logs)
    {
        if (!log)
        {
            continue;
        }
        try
        {
            const auto bytes = wl::format_v2::read_exact(*log, wl::format_v2::physical(config, first), length);
            for (const auto* value : batch)
            {
                const auto& ref = std::get<location>(value->data);
                const auto source = std::span(bytes).subspan(ref.position - first, page);
                require(crc32c(source) == value->crc, errc::io, "damaged logged page");
                prepare_images(1);
                auto slot = std::prev(images.end());
                slot->bytes.assign(source.begin(), source.end());
                slot->position = ref.position;
                ref.slot = slot;
                images.splice(images.begin(), images, slot);
            }
            return;
        }
        catch (const error&)
        {
            // A short read or a damaged image can still have a good mirror.
            continue;
        }
    }
    throw error(errc::io, "no verified logged page");
}

const byte_buffer& logged_session::state::load(const dirty& value) const
{
    if (const auto* local = std::get_if<byte_buffer>(&value.data))
    {
        return *local;
    }
    const auto& ref = std::get<location>(value.data);
    if (!writer || value.lsn <= space.committed)
    {
        if (ref.resident())
        {
            images.splice(images.begin(), images, ref.current());
        }
        else
        {
            const std::array batch{&value};
            fetch(batch);
        }
    }
    return ref.current()->bytes;
}

// The installer already scans the whole frozen prefix sequentially.
// Only forward copies need their images earlier, before freezing R.
// Selection returns them in log order (LSN then logical offset).
void logged_session::state::prefetch(const dirty_set::pack& plan) const
{
    std::vector<const dirty*> batch;
    std::uint64_t first = 0;
    std::uint64_t end = 0;
    for (const auto& p : plan.carry)
    {
        const auto& value = nodes.at(p.id.ino).pages.at(p.id.offset);
        const auto& ref = std::get<location>(value.data);
        if (ref.resident())
        {
            // Keep a hit ahead of the pages displaced by this batch.
            images.splice(images.begin(), images, ref.current());
            continue;
        }
        const auto pos = ref.position;
        if (!batch.empty()
            && (pos < end || pos - end > 64_KiB || pos + page - first > member_transfer
                || pos / config.segment_bytes != first / config.segment_bytes))
        {
            fetch(batch);
            batch.clear();
        }
        if (batch.empty())
        {
            first = pos / config.alignment * config.alignment;
        }
        end = pos + page;
        batch.push_back(&value);
    }
    if (!batch.empty())
    {
        fetch(batch);
    }
}
} // namespace tau::shora
