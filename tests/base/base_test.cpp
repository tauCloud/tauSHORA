#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void base_tests()
{
    byte_buffer vector{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    check(crc32c(vector) == 0xe3069283, "CRC32C known vector");
    byte_buffer unaligned(65536 + 7);
    std::mt19937 crc_input(77); // NOLINT(bugprone-random-generator-seed): fixed seeds reproduce failures
    for (auto& byte : unaligned)
    {
        byte = static_cast<std::uint8_t>(crc_input());
    }
    for (unsigned offset = 0; offset < 8; ++offset)
    {
        auto verify = [&](unsigned size)
        {
            auto input = std::span(unaligned).subspan(offset, size);
            std::uint32_t crc = UINT32_MAX;
            for (auto byte : input)
            {
                crc ^= byte;
                for (unsigned bit = 0; bit < 8; ++bit)
                {
                    crc = (crc >> 1) ^ ((crc & 1U) ? 0x82f63b78U : 0U);
                }
            }
            const auto split = size / 2;
            check(
                extend_crc32c(crc32c(input.first(split)), input.subspan(split)) == ~crc,
                "incremental extent CRC32C matches contiguous bytes"
            );
            check(crc32c(input) == ~crc, "CRC32C preserves the on-disk checksum across unaligned word boundaries");
        };
        for (unsigned size = 0; size <= 143; ++size)
        {
            verify(size);
        }
        for (auto size : {4079U, 4080U, 4081U, 4096U, 8159U, 8160U, 8161U, 65536U})
        {
            verify(size);
        }
    }
    auto record = frame(vector);
    check(unframe(record) == vector, "frame round trip");
    for (std::size_t i = 0; i < record.size(); ++i)
    {
        auto bad = record;
        bad[i] ^= 0x40;
        rejects([&] { unframe(bad); });
        rejects([&] { unframe(std::span(record).first(i)); });
    }
    rejects([] { checked_add(UINT64_MAX, 1); });
    rejects([] { checked_mul(UINT64_MAX, 2); });
    check(json_quote("\"\\\n") == R"("\"\\\u000a")", "JSON escaping");
}
} // namespace tau::shora::test
