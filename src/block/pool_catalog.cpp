#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/pool/catalog.hpp>

namespace tau::shora
{
namespace
{
// The pool directory lives in a translated volume on the anchor group.
class translated_pool_catalog final : public pool_catalog
{
public:
    explicit translated_pool_catalog(std::unique_ptr<block_volume> volume)
        : volume_(std::move(volume))
    {
    }

    std::uint64_t blocks() const override
    {
        return volume_->blocks();
    }

    byte_buffer read(std::uint64_t block, std::uint32_t count) const override
    {
        return volume_->read(block, count);
    }

    void write(std::uint64_t block, std::span<const std::uint8_t> bytes) override
    {
        volume_->write(block, bytes);
    }

    void flush() const override
    {
        volume_->flush();
    }

    void scrub() const override
    {
        volume_->scrub();
    }

    bool writable() const override
    {
        return volume_->writable();
    }

private:
    std::unique_ptr<block_volume> volume_;
};
} // namespace

std::unique_ptr<pool_catalog> open_pool_catalog(
    std::shared_ptr<stripe_array> anchor,
    const std::string& volume,
    std::optional<std::uint64_t> create_blocks
)
{
    auto translated = create_blocks ? std::make_unique<block_volume>(std::move(anchor), volume, *create_blocks)
                                    : std::make_unique<block_volume>(std::move(anchor), volume);
    return std::make_unique<translated_pool_catalog>(std::move(translated));
}
} // namespace tau::shora
