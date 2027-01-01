#include <tau/shora/meta/paged_index.hpp>

#include <algorithm>

namespace tau::shora
{
// Unpublished pages have no owners in the bitmap. The only file editor
// finishes this job before another edit. Native data checkpoints between
// slices may advance the store sequence without changing the file root.
struct paged_index::dense_fold
{
    page_ref source;
    std::vector<std::uint32_t> slots;
    std::vector<page_ref> children, parents;
    std::uint32_t entries = 0, next = 0;
    std::uint8_t level = 0;
};

bool paged_index::replace_dense(
    std::shared_ptr<dense_fold>& job,
    std::uint32_t pairs,
    const std::function<index_pair(std::uint32_t)>& read,
    const byte_buffer& context,
    bool sliced
)
{
    require(
        pairs <= key_limit_ / 2 && context.size() <= max_context && publication_ == index_publication::deferred
            && !dirty_count() && !pending_ && !repair_ && !poisoned_,
        errc::invalid,
        "index fold needs a clean dense tree"
    );
    const auto entries = pairs * 2;
    if (!job)
    {
        job = std::make_shared<dense_fold>();
        job->source = root_;
        job->entries = entries;
        std::uint32_t count = 0;
        auto size = entries;
        for (unsigned level = 0; level <= height_; ++level)
        {
            size = (size + 63) / 64;
            count += size;
        }
        require(count <= pages_ - used_ && count + height_ + 1 <= pages_, errc::no_space, "index fold exceeds reserve");
        job->slots = capture_slots(count);
        require(job->slots.size() == count, errc::corrupt, "wrong index fold reserve");
        cache_.clear();
        cache_index_.clear();
    }
    auto& state = *job;
    // No edit, repair or other publication can move this root between slices.
    require(state.source == root_ && state.entries == entries, errc::corrupt, "file changed during fold");
    constexpr auto pages_per_run = 16_MiB / page_size;
    const auto quantum = sliced ? std::min<std::size_t>(cache_limit_, pages_per_run) : pages_per_run;
    do
    {
        const auto sequence = checked_add(store_.sequence(), 1);
        byte_buffer buffer;
        buffer.reserve(quantum * page_size);
        std::vector<checkpoint_store::auxiliary_page> writes;
        while (state.next < state.slots.size() && buffer.size() < quantum * page_size)
        {
            const auto size = state.level ? state.children.size() : entries;
            const auto start = state.parents.size() * 64;
            const auto n = std::min<std::size_t>(64, size - start);
            index_node node{};
            node.level = state.level;
            node.prefix = start / 64;
            node.mask = UINT64_MAX >> (64 - n);
            if (state.level)
            {
                std::ranges::copy(std::span(state.children).subspan(start, n), node.children.begin());
            }
            else
            {
                for (std::size_t i = 0; i < n; i += 2)
                {
                    const auto pair = read(static_cast<std::uint32_t>((start + i) / 2));
                    node.values[i] = pair[0];
                    node.values[i + 1] = pair[1];
                }
            }
            auto& ref = state.parents.emplace_back(page_ref{state.slots[state.next++], sequence, 0});
            const auto bytes = encode(node, ref);
            ref.checksum = crc32c(bytes);
            remember(ref, node);
            const auto at = buffer.size();
            buffer.insert(buffer.end(), bytes.begin(), bytes.end());
            const auto offset = offset_ + std::uint64_t{ref.slot} * page_size;
            if (!writes.empty() && writes.back().offset + writes.back().bytes.size() == offset
                && writes.back().bytes.size() < 1_MiB)
            {
                auto& run = writes.back().bytes;
                run = {run.data(), run.size() + page_size};
            }
            else
            {
                writes.push_back({offset, std::span(buffer).subspan(at)});
            }
            if (start + n == size)
            {
                state.children = std::move(state.parents);
                state.parents.clear();
                ++state.level;
            }
        }
        // Flush and compare every copy before retaining a child reference
        // across a yield. A cut can forget the entire unfinished job.
        store_.write_verified_pages(writes);
        if (state.next == state.slots.size())
        {
            break;
        }
        if (sliced)
        {
            return false;
        }
    } while (true);
    require(!entries || (state.children.size() == 1 && state.level == height_ + 1), errc::corrupt, "invalid fold");
    const auto root = entries ? state.children.front() : page_ref{};
    publish(checkpoint(root, entries, context));
    std::ranges::fill(bitmap_, 0);
    for (auto slot : state.slots)
    {
        mark(slot, true);
    }
    used_ = state.next;
    writes_ += state.next;
    cursor_ = state.next ? state.slots.back() : 0;
    entries_ = live_entries_ = entries;
    root_ = root;
    context_ = live_context_ = context;
    job.reset();
    return true;
}
} // namespace tau::shora
