#include <tau/shora/device/device.hpp>

#include <algorithm>

namespace tau::shora
{
bool storage_device::is_zero(std::uint64_t offset, std::uint64_t length) const
{
    const auto capacity = size();
    require(offset <= capacity && length <= capacity - offset, errc::bounds, "device zero check out of bounds");
    while (length)
    {
        auto count = static_cast<std::size_t>(std::min<std::uint64_t>(1_MiB, length));
        auto bytes = read(offset, count);
        require(bytes.size() == count, errc::io, "short read during device zero check");
        if (std::ranges::any_of(bytes, [](auto b) { return b != 0; }))
        {
            return false;
        }
        offset += count;
        length -= count;
    }
    return true;
}
} // namespace tau::shora
