#include <tau/shora/array/translated_volume.hpp>

namespace tau::shora
{
bool has_translated_header(std::span<const std::uint8_t> sector, const std::string& volume)
{
    try
    {
        auto payload = unframe(sector);
        decoder d{payload};
        if (d.string() != translated_volume_magic)
        {
            return false;
        }
        const auto version = d.u32();
        return (version == 3 || version == 4) && d.string() == volume;
    }
    catch (const error&)
    {
        return false;
    }
}
} // namespace tau::shora
