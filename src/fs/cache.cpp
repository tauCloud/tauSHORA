#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
void shora_fs::configure_cache(std::size_t bytes, bool automatic, std::shared_ptr<record_cache> tier)
{
    cache_ = std::make_unique<file_cache>(bytes, automatic, std::move(tier));
}

file_cache::file shora_fs::snapshot(std::uint64_t ino) const
{
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    const auto& item = nodes_.at(ino);
    // The mount serializes the entire call, including the synchronous loader.
    return {
        ino,
        item.version,
        item.info.size,
        [this, ino](auto offset, auto length) { return uncached(ino, offset, length); },
        {},
        true
    };
}

void shora_fs::changed(inode& item)
{
    item.version = transaction_;
    if (cache_)
    {
        cache_->retire(item.info.ino);
    }
}

byte_buffer shora_fs::read_clean(std::uint64_t ino, std::uint64_t offset, std::size_t length, bool demand) const
{
    auto source = snapshot(ino);
    source.demand = demand;
    if (!length || offset >= source.size)
    {
        return {};
    }
    if (!cache_)
    {
        return uncached(ino, offset, length);
    }
    return cache_->read(source, offset, std::min<std::uint64_t>(length, source.size - offset));
}

void shora_fs::cache_file(
    std::uint64_t ino,
    selection action,
    std::uint64_t offset,
    std::optional<std::uint64_t> length
)
{
    if (action == selection::pin || action == selection::prefetch)
    {
        require_live();
        drain_append();
        drain_staged(ino);
    }
    auto source = snapshot(ino);
    require(cache_ != nullptr, errc::unsupported, "cache disabled");
    switch (action)
    {
        case selection::prefetch:
            cache_->prefetch(source, offset, length);
            break;
        case selection::pin:
            cache_->pin(source, offset, length);
            break;
        case selection::unpin:
            cache_->unpin(source, offset, length);
            break;
        case selection::drop:
            require(!offset && !length, errc::invalid, "drop takes a whole file");
            cache_->invalidate(ino);
            break;
        default:
            throw error(errc::invalid, "unknown cache action");
    }
}

file_cache::statistics shora_fs::cache_stats() const
{
    return cache_ ? cache_->stats() : file_cache::statistics{};
}

file_cache::tier_statistics shora_fs::tier_stats() const
{
    return cache_ ? cache_->tier_stats() : file_cache::tier_statistics{};
}

void shora_fs::clear_cache()
{
    if (cache_)
    {
        cache_->clear();
    }
}
} // namespace tau::shora
