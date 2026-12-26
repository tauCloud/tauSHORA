#pragma once
#include "../tests/support/v9.hpp"

namespace tau::shora::test
{
// Bounded scratch storage. Avoid an ever-growing list of unflushed
// simulated writes. Neither scratch participates in recovery.
class v9_scratch final : public storage_device
{
    v9_media image_;

public:
    v9_scratch(const char* name, std::uint64_t size)
        : image_(name, size)
    {
    }

    const std::string& identity() const override
    {
        return image_.identity;
    }

    std::uint64_t size() const override
    {
        return image_.bytes;
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return image_.read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        image_.overwrite(offset, data);
    }

    void flush() override
    {
    }
};
} // namespace tau::shora::test
