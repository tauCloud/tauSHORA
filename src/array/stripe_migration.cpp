#include <tau/shora/array/migration.hpp>
#include <tau/shora/array/stripe_array.hpp>
#include "stripe_internal.hpp"

namespace tau::shora
{
// Both arrays are private to this operation, with inline commits and no
// background writers. Never export physical bands, page references, journal
// epochs, old checksums or any recovery/maintenance state to the new store.
class native_migration
{
    static std::shared_ptr<stripe_array> inspect(
        const zoned_file_set& members,
        std::uint32_t version,
        migration_validator validate
    )
    {
        auto store = checkpoint_store::assemble(members.metadata, false);
        require(
            store.healthy() && !store.maintenance() && store.members().size() == members.data.size(),
            errc::unavailable,
            "migration needs a complete healthy native array"
        );
        array_options options;
        options.stripe_cache_bytes = 0;
        options.require_clean_history = true;
        auto array = std::make_shared<stripe_array>(std::move(store), members.data, options);
        require(array->format_version() == version, errc::unsupported, "unexpected migration array version");
        require(
            !array->writable() && !array->journal_loss() && array->redundancy_restored() && !array->rebuild_status()
                && !array->maintenance_status(),
            errc::resource,
            "finish native jobs before migration"
        );
        for (const auto& [name, zones] : array->volumes_)
        {
            require(!name.starts_with("tau-pool/"), errc::unsupported, "migration of a pool group is unsupported");
        }
        array->scrub();
        for (const auto& [id, index] : array->indexes_)
        {
            if (id == stripe_array::checksum_index)
            {
                continue;
            }
            require(validate, errc::unsupported, "migration needs an index validator");
            validate(array, index.owner, id);
        }
        return array;
    }

    // Enumerate only live radix paths, including journal replay. A sparse
    // block index may have billions of absent keys. Drop the index lock
    // before passing each leaf to the other array.
    template <typename Visitor>
    static std::uint64_t visit(const paged_index& tree, Visitor consume)
    {
        std::uint64_t entries = 0;
        const auto walk = [&](auto&& self, paged_index::page_ref ref, std::uint8_t level, std::uint64_t prefix) -> void
        {
            paged_index::index_node node;
            {
                const std::scoped_lock lock(tree.mutex_);
                auto it = tree.overlay_.find({level, prefix});
                if (it != tree.overlay_.end())
                {
                    node = it->second.node;
                }
                else
                {
                    require(ref.present(), errc::corrupt, "missing migration index child");
                    node = tree.load(ref, level, prefix);
                }
            }
            std::vector<paged_index::index_change> changes;
            for (auto bits = node.mask; bits; bits &= bits - 1)
            {
                const auto slot = static_cast<unsigned>(std::countr_zero(bits));
                const auto key = checked_add(checked_mul(prefix, 64), slot);
                if (level)
                {
                    self(self, node.children[slot], static_cast<std::uint8_t>(level - 1), key);
                }
                else
                {
                    require(key < tree.key_limit(), errc::corrupt, "migration index exceeds key limit");
                    changes.push_back({key, node.values[slot]});
                }
            }
            if (!changes.empty())
            {
                consume(changes);
                entries = checked_add(entries, changes.size());
            }
        };
        auto count = tree.stats().entries;
        if (count)
        {
            walk(walk, tree.root_, tree.height_, 0);
        }
        require(entries == count, errc::corrupt, "incomplete migration index");
        return entries;
    }

    static void indexes(const stripe_array& src, stripe_array& dst, bool verify, native_migration_report& report)
    {
        for (const auto& [id, item] : src.indexes_)
        {
            if (id == stripe_array::checksum_index)
            {
                continue;
            }
            const auto& tree = *item.tree;
            auto lease = dst.acquire_volume(item.owner);
            if (!verify)
            {
                dst.create_index(item.owner, id, tree.key_limit(), item.pages, lease);
            }
            require(
                dst.indexes_.at(id).owner == item.owner && tree.key_limit() == dst.index_limit(id)
                    && dst.index_stats(id).total_pages == item.pages,
                errc::corrupt,
                "migration index geometry mismatch"
            );
            const auto entries = visit(
                tree,
                [&](std::span<const paged_index::index_change> changes)
                {
                    if (verify)
                    {
                        for (const auto& change : changes)
                        {
                            require(
                                dst.index_get(id, change.key) == change.value,
                                errc::corrupt,
                                "migration index mismatch"
                            );
                        }
                    }
                    else
                    {
                        dst.index_apply(item.owner, id, changes, {}, lease);
                    }
                }
            );
            auto context = tree.context();
            if (verify)
            {
                require(
                    dst.index_context(id) == context && dst.index_stats(id).entries == entries,
                    errc::corrupt,
                    "migration index root mismatch"
                );
                report.index_entries = checked_add(report.index_entries, entries);
            }
            else if (!context.empty())
            {
                dst.index_apply(item.owner, id, {}, context, lease);
            }
        }
    }

    static void data(const stripe_array& src, stripe_array& dst, bool verify, native_migration_report& report)
    {
        const auto zones = src.report_zones();
        const auto copied = dst.report_zones();
        require(
            zones.size() == copied.size() && src.volumes_ == dst.volumes_ && src.unit_ == dst.unit_
                && src.rotate_ == dst.rotate_ && src.block_size() == dst.block_size()
                && src.store_.config().layout == dst.store_.config().layout && src.identity() != dst.identity(),
            errc::corrupt,
            "migration geometry mismatch"
        );
        const auto chunk = std::min(src.stripe_io_limit(), dst.stripe_write_limit()) / src.block_size();
        require(chunk && chunk <= UINT32_MAX, errc::bounds, "invalid migration transfer limit");
        // Open states are volatile. Recovery presents them closed or empty.
        // Finish short zones before consuming the source's active-zone budget.
        for (auto state : {zone_state::full, zone_state::closed, zone_state::empty})
        {
            for (std::uint32_t i = 0; i < zones.size(); ++i)
            {
                const auto& zone = zones[i];
                if (zone.state != state)
                {
                    continue;
                }
                const auto& other = copied[i];
                require(
                    zone.start == other.start && zone.length == other.length && zone.capacity == other.capacity
                        && zone.generation == other.generation,
                    errc::corrupt,
                    "migration logical zone mismatch"
                );
                // FINISH advertises capacity at wp even after a short write.
                const auto bytes = src.valid_bytes(src.snapshot(i));
                require(
                    bytes % src.block_size() == 0 && bytes / src.block_size() <= zone.capacity,
                    errc::corrupt,
                    "invalid migration data length"
                );
                if (verify)
                {
                    require(
                        other.wp == zone.wp && other.state == state && bytes == dst.valid_bytes(dst.snapshot(i)),
                        errc::corrupt,
                        "migration durable zone state mismatch"
                    );
                    report.bytes = checked_add(report.bytes, bytes);
                }
                for (std::uint64_t offset = 0; offset < bytes / src.block_size();)
                {
                    auto count = static_cast<std::uint32_t>(std::min(chunk, bytes / src.block_size() - offset));
                    auto lba = checked_add(zone.start, offset);
                    auto input = src.read(lba, count);
                    if (verify)
                    {
                        require(input == dst.read(lba, count), errc::corrupt, "migration data mismatch");
                    }
                    else
                    {
                        dst.write(lba, input);
                    }
                    offset += count;
                }
                if (!verify && state == zone_state::full)
                {
                    dst.manage(i, zone_op::finish);
                }
                else if (!verify && state == zone_state::closed)
                {
                    dst.manage(i, zone_op::close);
                }
            }
        }
    }

public:
    static native_migration_report copy(
        const zoned_file_set& source,
        std::span<const std::string> paths,
        migration_validator validate
    )
    {
        require(
            !paths.empty() && paths.size() == source.data.size() && paths.size() == source.metadata.size(),
            errc::invalid,
            "migration needs paired members"
        );
        for (std::size_t i = 0; i < paths.size(); ++i)
        {
            const auto file = std::dynamic_pointer_cast<file_zoned_device>(source.data[i]);
            require(
                file && file->metadata() == source.metadata[i] && !file->write_enabled(),
                errc::invalid,
                "migration requires read-only file members"
            );
        }
        const auto src = inspect(source, 8, validate);
        native_migration_report report{src->zone_count_, src->volumes_.size()};
        const auto physical =
            src->physical_zones_ <= 1024 ? src->physical_zones_ : std::max(src->physical_zones_, src->zone_count_ + 4);
        // Use at least the source CMR reservation. Each additional group of
        // up to 1,024 physical zones gets another full v8 checksum tree's
        // worth of space. Allow for alignment and the larger dirty overlay.
        const auto extra =
            checked_mul((physical - 1) / 1024, checked_mul(src->checksum_tree_pages(), paged_index::page_size));
        const auto need = checked_add(
            src->metadata_bytes(),
            checked_add(stripe_array::map_region_size(physical), checked_add(32_MiB, extra))
        );
        const auto bytes = std::min<std::uint64_t>(256_GiB, std::max(source.metadata.front()->size(), need));
        {
            zoned_file_set files;
            for (const auto& path : paths)
            {
                auto file = file_zoned_device::create(path, src->geometry_, physical, bytes);
                files.metadata.push_back(file->metadata());
                files.data.push_back(std::move(file));
            }
            array_options options;
            options.format_version = 9;
            options.journal_bytes = src->journal_.region_bytes;
            options.stripe_cache_bytes = 0;
            stripe_array dst(
                checkpoint_store::create(files.metadata, src->store_.config(), src->store_.pool()),
                files.data,
                src->zone_count_,
                src->unit_,
                src->rotate_,
                options
            );
            {
                const stripe_array::exclusive_section section(dst);
                // shoraFS extents carry logical generations. Seed them on
                // empty zones before the first data write, even after reset.
                for (std::uint32_t i = 0; i < src->zone_count_; ++i)
                {
                    auto& zone = dst.zones_[i];
                    zone.current.generation = src->zones_[i].current.generation;
                    zone.change_tail();
                    dst.mark_dirty(i);
                }
                dst.publish_volumes(src->volumes_);
            }
            data(*src, dst, false, report);
            dst.flush();
            indexes(*src, dst, false, report);
            dst.flush();
            dst.close();
        }
        auto fresh = inspect(open_zoned_files(paths, false), 9, validate);
        data(*src, *fresh, true, report);
        indexes(*src, *fresh, true, report);
        return report;
    }
};

native_migration_report migrate_v8_files(
    const zoned_file_set& source,
    std::span<const std::string> targets,
    migration_validator validate
)
{
    return native_migration::copy(source, targets, validate);
}
} // namespace tau::shora
