#include <tau/shora/device/device.hpp>

#include <algorithm>

namespace tau::shora
{
byte_buffer storage_device::read_range(std::uint64_t offset, std::size_t length) const
{
    if (length <= member_transfer)
    {
        return read(offset, length);
    }
    require(offset <= size() && length <= size() - offset, errc::bounds, "device read out of bounds");
    byte_buffer result;
    result.reserve(length);
    while (result.size() < length)
    {
        const auto count = std::min(length - result.size(), member_transfer);
        const auto part = read(offset + result.size(), count);
        require(part.size() == count, errc::io, "short device range read");
        result.insert(result.end(), part.begin(), part.end());
    }
    return result;
}

void storage_device::write_range(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    if (bytes.size() > member_transfer)
    {
        require(offset <= size() && bytes.size() <= size() - offset, errc::bounds, "device write out of bounds");
        while (bytes.size() > member_transfer)
        {
            write(offset, bytes.first(member_transfer));
            offset += member_transfer;
            bytes = bytes.subspan(member_transfer);
        }
    }
    write(offset, bytes);
}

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
