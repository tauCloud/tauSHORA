// Instantiates the shared-core templates so that scripts/check_core.py can build them with
// -fno-exceptions -fno-rtti and inspect the object for allocation and C++ runtime symbols. Include only
// core headers here. shora_tests links this file but never calls it.
#include <tau/shora/base/byte_io.hpp>
#include <tau/shora/base/config.hpp>
#include <tau/shora/base/core.hpp>
#include <tau/shora/base/result.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace tau::shora
{
namespace
{
// Every special member is user-provided, so result takes its non-trivial paths.
struct non_trivial
{
    std::uint64_t value = 0;

    explicit non_trivial(std::uint64_t v) noexcept
        : value(v)
    {
    }

    // NOLINTNEXTLINE(modernize-use-equals-default): user-provided on purpose, see above
    non_trivial(const non_trivial& other) noexcept
        : value(other.value)
    {
    }

    non_trivial(non_trivial&& other) noexcept
        : value(other.value)
    {
    }

    non_trivial& operator=(const non_trivial& other) noexcept
    {
        if (this != &other)
        {
            value = other.value;
        }
        return *this;
    }

    non_trivial& operator=(non_trivial&& other) noexcept
    {
        value = other.value;
        return *this;
    }

    ~non_trivial()
    {
        value = 0;
    }
};
} // namespace

template class result<non_trivial>;
template class result<std::uint64_t>;
template class result<std::span<const std::uint8_t>>;

namespace
{
[[gnu::used]] status encode(std::span<std::uint8_t> buffer, std::uint64_t v)
{
    byte_writer writer(buffer);
    TAU_SHORA_TRY(writer.u8(static_cast<std::uint8_t>(v)));
    TAU_SHORA_TRY(writer.u16(static_cast<std::uint16_t>(v)));
    TAU_SHORA_TRY(writer.u32(static_cast<std::uint32_t>(v)));
    TAU_SHORA_TRY(writer.u64(v));
    TAU_SHORA_TRY(writer.bytes(writer.written().first(1)));
    TAU_SHORA_TRY(writer.blob(writer.written().first(2)));
    TAU_SHORA_TRY(writer.zeros(writer.remaining() / 2));
    return {};
}

[[gnu::used]] result<std::uint64_t> decode(std::span<const std::uint8_t> bytes)
{
    byte_reader reader(bytes);
    TAU_SHORA_TRY_ASSIGN(auto a, reader.u8());
    TAU_SHORA_TRY_ASSIGN(auto b, reader.u16());
    TAU_SHORA_TRY_ASSIGN(auto c, reader.u32());
    TAU_SHORA_TRY_ASSIGN(auto d, reader.u64());
    TAU_SHORA_TRY_ASSIGN(auto view, reader.bytes(1));
    TAU_SHORA_TRY_ASSIGN(auto blob, reader.blob(16));
    TAU_SHORA_TRY(reader.skip(reader.remaining()));
    TAU_SHORA_TRY(reader.end());
    TAU_SHORA_TRY_ASSIGN(auto sum, try_add(a, b));
    TAU_SHORA_TRY_ASSIGN(sum, try_mul(sum, c));
    TAU_SHORA_TRY_ASSIGN(sum, try_sub(sum, view.size()));
    TAU_SHORA_TRY_ASSIGN(auto narrow, try_narrow<std::uint32_t>(d));
    TAU_SHORA_TRY_ASSIGN(auto signed_value, try_narrow<std::int16_t>(narrow));

    result<non_trivial> first{non_trivial(sum)};
    auto second = first;
    second = fail(errc::corrupt, "instance");
    second = first;
    second = std::move(first);
    result<non_trivial> third(std::move(second));
    auto fallback = third.value_or(non_trivial(1)).value;
    auto moved = std::move(third).value_or(non_trivial(2)).value;
    status done;
    done.value();
    return crc32c(blob) + fallback + moved + static_cast<std::uint64_t>(signed_value)
           + (per_request_durability ? 1U : 0U);
}
} // namespace
} // namespace tau::shora
