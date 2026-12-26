#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
void shora_fs::configure_cache(
    std::size_t bytes,
    bool automatic,
    std::shared_ptr<record_cache> tier,
    bool recent_writes
)
{
    if (bounded_)
    {
        require(!bytes && !tier && !recent_writes, errc::unsupported, "file caching disabled in bounded mode");
        return;
    }
    require(
        !recent_writes || (tier && automatic && bytes >= page && format_version() == 3),
        errc::invalid,
        "recent writes require Format 3 and automatic external caching"
    );
    cache_ = std::make_unique<file_cache>(bytes, automatic, std::move(tier));
    recent_writes_ = recent_writes;
}

file_cache::file shora_fs::snapshot(std::uint64_t ino) const
{
    require(nodes_.contains(ino) && !nodes_.at(ino).info.directory, errc::invalid, "not a regular file");
    const auto& item = nodes_.at(ino);
    // The mount serializes the entire call, including the synchronous loader.
    file_cache::file source{
        ino,
        item.version,
        item.info.size,
        [this, ino](auto offset, auto length) { return uncached(ino, offset, length); },
        {},
        true
    };
    if (recent_writes_)
    {
        source.mapped = [this, ino](auto number, auto lba, auto generation)
        {
            const auto offset = number * page;
            const auto run = tree_mapping(nodes_.at(ino), offset);
            // Never accept a partial EOF page, including a retained prefix
            // after truncate followed by sparse growth.
            if (!run || run->end() < offset + page || run->generation != generation
                || run->lba + (offset - run->offset) / array_.block_size() != lba)
            {
                return false;
            }
            validate_extent(*run, array_.report_volume_zone(volume_, run->lba / zone_length_));
            return true;
        };
    }
    return source;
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
    require(!bounded_, errc::unsupported, "file caching disabled in bounded mode");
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
