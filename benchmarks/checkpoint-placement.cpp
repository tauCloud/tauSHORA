// Reproduce the map pressure of a 16 GiB translated volume without data
// devices. Counts physical extents and publication work, never wall time.
#include "../tests/support/fixtures.hpp"

#include <charconv>
#include <numeric>

int main(int argc, char** argv)
{
    using namespace tau::shora;
    auto number = [](std::string_view arg)
    {
        unsigned n = 0;
        auto result = std::from_chars(arg.begin(), arg.end(), n);
        if (result.ec != std::errc{} || result.ptr != arg.end())
        {
            return UINT32_MAX;
        }
        return n;
    };
    const auto mib = argc > 1 ? number(argv[1]) : 0;
    const auto seed = argc > 2 ? number(argv[2]) : 47011;
    if (argc > 3 || mib > 256 || seed == UINT32_MAX)
    {
        std::cerr << "usage: shora_checkpoint_placement [EXTRA_MIB (0..256) [SEED]]\n";
        return 2;
    }
    const unsigned pages = 65536 + 1024 + 16 + 1 + 33 * 4 + mib * 256;
    constexpr unsigned keys = 16 * 1024 * 1024 / 4;
    test::test_rig rig({raid_layout::mirror, 2}, checkpoint_store::media_size + pages * 4096ULL);
    auto store = rig.create();
    paged_index tree(store, {0, keys, pages, 4096}, [&](const byte_buffer& root) { store.commit(root); });
    tree.set_publication(index_publication::deferred);
    std::mt19937 rng(seed);
    std::cout << "phase,publications,pages,extents,max_extents,max_writes\n";
    for (unsigned phase = 0; phase < 5; ++phase)
    {
        bool hot = phase == 4;
        std::vector<unsigned> order(hot ? 65536 : 61440);
        std::iota(order.begin(), order.end(), 0);
        std::shuffle(order.begin(), order.end(), rng);
        unsigned total = 0;
        unsigned written = 0;
        unsigned runs = 0;
        unsigned peak = 0;
        unsigned max_writes = 0;
        auto checkpoint = [&]
        {
            if (!tree.dirty_pages())
            {
                return;
            }
            auto capture = value_or_throw(tree.capture(store.sequence() + 1));
            std::vector<std::uint64_t> offsets;
            offsets.reserve(capture.pages.size());
            for (const auto& page : capture.pages)
            {
                offsets.push_back(page.offset);
            }
            std::ranges::sort(offsets);
            unsigned n = 0;
            unsigned writes = 0;
            unsigned length = 0;
            std::uint64_t next = UINT64_MAX;
            for (auto at : offsets)
            {
                if (at != next)
                {
                    ++n;
                    length = 0;
                }
                if (length++ % 256 == 0)
                {
                    ++writes;
                }
                next = at + 4096;
            }
            ++total;
            written += offsets.size();
            runs += n;
            peak = std::max(peak, n);
            max_writes = std::max(max_writes, writes);
            store.write_verified_pages(capture.pages);
            store.commit(capture.root);
            tree.checkpoint_durable(capture);
        };
        const unsigned width = hot ? 1 : 16;
        std::vector<paged_index::index_change> changes(width);
        unsigned completed = 0;
        for (auto item : order)
        {
            for (unsigned j = 0; j < width; ++j)
            {
                auto key = hot ? 2048 + item : (phase * 61440 + item) * 16 + j;
                changes[j] = {key, paged_index::index_payload{static_cast<std::uint8_t>(phase + 1)}};
            }
            try
            {
                tree.apply_deferred(changes);
            }
            catch (const error& e)
            {
                if (e.code != errc::no_space)
                {
                    throw;
                }
                checkpoint();
                tree.apply_deferred(changes);
            }
            if (++completed % (hot ? 8192 : 256) == 0 && tree.checkpoint_due(192))
            {
                checkpoint();
            }
        }
        checkpoint();
        std::cout << phase + 1 << ',' << total << ',' << written << ',' << runs << ',' << peak << ',' << max_writes
                  << '\n';
    }
    tree.scrub();
}
