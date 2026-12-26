#include <tau/shora/array/migration.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "commands.hpp"

#include <filesystem>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tau::shora::cli
{
namespace
{
struct directory
{
    int fd;

    explicit directory(int descriptor)
        : fd(descriptor)
    {
    }

    directory(const directory&) = delete;
    directory& operator=(const directory&) = delete;
    directory(directory&&) = delete;
    directory& operator=(directory&&) = delete;

    ~directory()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }
};

void validate_index(const std::shared_ptr<stripe_array>& array, const std::string& owner, const std::string& id)
{
    if (id == "fs/" + owner)
    {
        shora_fs reader(*array, owner, shora_fs::mode::check);
    }
    else if (id == "block/" + owner)
    {
        block_volume(array, owner).scrub();
    }
    else
    {
        throw error(errc::unsupported, "unknown native index cannot be relocated");
    }
}

void migrate(const invocation& in)
{
    const std::filesystem::path target(in.argv[2]);
    const auto name = target.filename().string();
    require(!name.empty() && name != "." && name != "..", errc::invalid, "expected a new destination directory");
    const auto parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
    const directory base{::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC)};
    require(base.fd >= 0, errc::io, "cannot open migration parent directory");
    struct stat status{};
    require(
        ::fstatat(base.fd, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT,
        errc::invalid,
        "migration destination must not exist"
    );

    // Only regular-file adapters. Keep shared source locks across the final
    // directory rename. An interrupted run never adopts an earlier scratch set.
    const std::vector<std::string> inputs(in.argv + 3, in.argv + in.argc);
    for (const auto& path : inputs)
    {
        require(
            std::filesystem::is_regular_file(std::filesystem::symlink_status(path)),
            errc::invalid,
            "migration accepts regular files only"
        );
    }
    auto source = open_zoned_files(inputs, false);
    const auto scratch = ".shora-v9-" + random_uuid();
    require(::mkdirat(base.fd, scratch.c_str(), 0700) == 0, errc::io, "cannot create private migration directory");
    const directory work{::openat(base.fd, scratch.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    std::vector<std::string> outputs;
    native_migration_report report;
    try
    {
        require(work.fd >= 0, errc::io, "cannot open private migration directory");
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            outputs.push_back("/proc/self/fd/" + std::to_string(work.fd) + "/member-" + std::to_string(i));
        }
        report = migrate_v8_files(source, outputs, validate_index);
        require(::fsync(work.fd) == 0, errc::io, "cannot persist migration directory");
        require(
            ::renameat2(base.fd, scratch.c_str(), base.fd, name.c_str(), RENAME_NOREPLACE) == 0,
            errc::io,
            "cannot publish migration directory without replacing an existing path"
        );
    }
    catch (...)
    {
        for (const auto& path : outputs)
        {
            ::unlink(path.c_str());
        }
        ::unlinkat(base.fd, scratch.c_str(), AT_REMOVEDIR);
        throw;
    }
    require(::fsync(base.fd) == 0, errc::io, "destination published but parent sync failed, inspect before use");
    std::cout << R"({"source_version":8,"format_version":9,"members":)" << outputs.size() << R"(,"zones":)"
              << report.zones << R"(,"volumes":)" << report.volumes << R"(,"verified_bytes":)" << report.bytes
              << R"(,"verified_index_entries":)" << report.index_entries << "}\n";
}
} // namespace

void add_migration_commands(std::vector<command>& commands)
{
    commands.push_back(
        {{"native-migrate-v9"},
         [](const invocation& in) { return in.command == "native-migrate-v9" && in.argc >= 4; },
         migrate}
    );
}
} // namespace tau::shora::cli
