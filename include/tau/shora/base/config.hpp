#pragma once

// Compile-time build configuration shared by core and runtime code. Part of the freestanding core.

namespace tau::shora
{
// D8 (RFC 0023 section 2.5): every mutating request is FUA. Set through
// TAU_SHORA_PER_REQUEST_DURABILITY, which the xmake option per_request_durability will define in
// S1-8a; false when the macro is undefined.
#if defined(TAU_SHORA_PER_REQUEST_DURABILITY)
inline constexpr bool per_request_durability = TAU_SHORA_PER_REQUEST_DURABILITY != 0;
#else
inline constexpr bool per_request_durability = false;
#endif
} // namespace tau::shora
