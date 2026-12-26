#include <tau/shora/fs/read_ahead.hpp>
#include "../support/cases.hpp"
#include "../support/harness.hpp"

namespace tau::shora::test
{
namespace
{
constexpr std::size_t page = 4096;
} // namespace

void fs_read_ahead_tests()
{
    fs_read_ahead window(4 * page);
    byte_buffer data(12 * page + 17, 0);
    std::vector<std::size_t> requests;
    bool corrupt = false;
    bool fail_alloc = false;
    bool overallocate = false;
    const auto read = [&](fs_read_ahead& cache,
                          std::uint64_t ino,
                          std::uint64_t handle,
                          std::size_t offset,
                          std::size_t length = page)
    {
        byte_buffer result;
        cache.read(
            ino,
            handle,
            offset,
            length,
            [&](std::size_t amount)
            {
                requests.push_back(amount);
                if (corrupt && offset + amount > 2 * page)
                {
                    throw error(errc::corrupt, "injected corrupt extent");
                }
                if (fail_alloc && amount > page)
                {
                    throw std::bad_alloc();
                }
                auto available = std::min(amount, data.size() - offset);
                auto portion = std::span(data).subspan(offset, available);
                byte_buffer bytes(portion.begin(), portion.end());
                if (overallocate)
                {
                    bytes.reserve(16 * page);
                }
                return bytes;
            },
            [&](std::span<const std::uint8_t> bytes) { result.assign(bytes.begin(), bytes.end()); }
        );
        auto expected = std::span(data).subspan(offset, std::min(length, data.size() - offset));
        check(std::ranges::equal(result, expected), "wrong prefetched bytes");
    };

    fs_read_ahead disabled(0);
    read(disabled, 1, 1, 0);
    read(disabled, 1, 1, page);
    check(requests == std::vector<std::size_t>{page, page}, "default prefetch must be off");
    requests.clear();
    read(window, 1, 1, 0);
    read(window, 1, 1, page);
    read(window, 1, 1, 2 * page);
    check(requests == std::vector<std::size_t>{page, 4 * page} && window.stats().hits == 1, "adjacent read not served");
    read(window, 1, 2, 3 * page);
    read(window, 1, 2, page);
    read(window, 2, 2, 2 * page);
    check(requests.size() == 5 && requests[2] == page && requests[3] == page && requests[4] == page, "false stream");
    read(window, 2, 2, 3 * page);
    data[4 * page] = 7;
    window.invalidate(2);
    read(window, 2, 2, 4 * page);
    read(window, 2, 2, 5 * page, 6 * page);
    check(requests.back() == 6 * page, "large demand read split");
    read(window, 2, 2, 11 * page);
    read(window, 2, 2, 12 * page);
    read(window, 2, 2, data.size());
    check(window.stats().peak <= 4 * page, "window limit");

    corrupt = true;
    read(window, 1, 1, 0);
    read(window, 1, 1, page);
    check(window.stats().fallbacks == 1 && requests.back() == page, "speculation poisoned valid demand");
    rejects([&] { read(window, 1, 1, 2 * page); });
    corrupt = false;
    fail_alloc = true;
    read(window, 1, 1, 0);
    read(window, 1, 1, page);
    check(window.stats().fallbacks == 3 && requests.back() == page, "allocation failure did not fall back");
    fail_alloc = false;
    overallocate = true;
    const auto fills = window.stats().fills;
    read(window, 1, 1, 2 * page);
    check(window.stats().fills == fills, "oversized allocation retained");
}
} // namespace tau::shora::test
