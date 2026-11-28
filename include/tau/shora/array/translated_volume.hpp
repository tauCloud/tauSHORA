#pragma once
#include <tau/shora/base/base.hpp>

#include <string_view>

namespace tau::shora
{
// The array refuses native operations that would corrupt a volume owned by the
// block translation layer. It defines that contract here, so the array does not
// depend on the translation layer; block_volume conforms to it.

// Logical block size of every translated volume.
inline constexpr std::uint32_t translated_block_size = 4096;

// Identifies the header that block translation writes into the first sector.
inline constexpr std::string_view translated_volume_magic = "tauSHORA-block-volume";

// True when `sector` starts with a translation header for `volume`. Raw zoned
// volumes may hold arbitrary user data there, so a malformed record is not one.
bool has_translated_header(std::span<const std::uint8_t> sector, const std::string& volume);
} // namespace tau::shora
