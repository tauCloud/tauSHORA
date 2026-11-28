#pragma once
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace tau::shora {
using Bytes = std::vector<std::uint8_t>;
enum class Errc { invalid, bounds, corrupt, unavailable, no_space, resource, read_only, unsupported, io };
class Error : public std::runtime_error {
public:
    Errc code;
    Error(Errc c, const std::string& message) : std::runtime_error(message), code(c) {}
};
inline void require(bool condition, Errc c, const std::string& message) {
    if (!condition) throw Error(c, message);
}
std::uint64_t checked_add(std::uint64_t a, std::uint64_t b);
std::uint64_t checked_mul(std::uint64_t a, std::uint64_t b);
std::uint32_t crc32c(std::span<const std::uint8_t> bytes);
struct Encoder {
    Bytes bytes;
    void u8(std::uint8_t v);
    void u32(std::uint32_t v);
    void u64(std::uint64_t v);
    void blob(std::span<const std::uint8_t> v);
    void string(const std::string& v);
};
struct Decoder {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    std::uint8_t u8();
    std::uint32_t u32();
    std::uint64_t u64();
    Bytes blob(std::size_t maximum = 1024 * 1024);
    std::string string();
    void end() const;
};
Bytes frame(std::span<const std::uint8_t> payload);
Bytes unframe(std::span<const std::uint8_t> record);
std::string json_quote(const std::string& text);
}
