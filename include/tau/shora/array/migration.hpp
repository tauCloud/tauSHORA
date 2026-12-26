#pragma once
#include <tau/shora/device/file_zoned.hpp>

namespace tau::shora
{
class stripe_array;
// Called on each read-only assembly for every non-native index. The
// owning frontend must validate that its keys and values are relocatable.
using migration_validator =
    void (*)(const std::shared_ptr<stripe_array>&, const std::string& owner, const std::string& id);

struct native_migration_report
{
    std::uint32_t zones = 0;
    std::size_t volumes = 0;
    std::uint64_t bytes = 0;
    std::uint64_t index_entries = 0;
};

// The caller keeps all source members open read-only through publication.
// Target names must be fresh files in a private staging directory. Publish
// only after this returns, retaining the original array for rollback.
native_migration_report migrate_v8_files(
    const zoned_file_set& source,
    std::span<const std::string> targets,
    migration_validator validate = nullptr
);
} // namespace tau::shora
