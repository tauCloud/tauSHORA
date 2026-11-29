#pragma once
#include <tau/shora/array/stripe_array.hpp>

#include <memory>
#include <optional>

namespace tau::shora
{
// Overwrite-capable block space on the anchor group that holds the pool
// directory. Native zones are append-only, so the pool cannot keep its directory
// there directly. The pool sees only this interface; today the block
// translation layer provides it (src/block/pool_catalog.cpp). Blocks are
// translated_block_size bytes.
class pool_catalog
{
public:
    virtual ~pool_catalog() = default;
    virtual std::uint64_t blocks() const = 0;
    virtual byte_buffer read(std::uint64_t block, std::uint32_t count) const = 0;
    virtual void write(std::uint64_t block, std::span<const std::uint8_t> bytes) = 0;
    virtual void flush() const = 0;
    virtual void scrub() const = 0;
    virtual bool writable() const = 0;
};

// Opens the catalog stored in `volume` on `anchor`. With `create_blocks`, the
// volume must be empty and is formatted with that many blocks.
std::unique_ptr<pool_catalog> open_pool_catalog(
    std::shared_ptr<stripe_array> anchor,
    const std::string& volume,
    std::optional<std::uint64_t> create_blocks
);
} // namespace tau::shora
