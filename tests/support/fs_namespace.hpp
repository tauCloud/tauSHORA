#pragma once
#include <tau/shora/fs/shora_fs.hpp>
#include "harness.hpp"

#include <string_view>

// The manifest is built before the cold open. Keep it out of both the
// mount delta and the timed walk. No access times advance via the C++ API.
namespace tau::shora::test
{
struct namespace_image
{
    enum class shape
    {
        empty,
        long_names,
        nested
    };

    std::vector<shora_fs::file> records;
    shora_fs::attributes root_attrs;
    std::size_t directories = 0, name_bytes = 0;
    static constexpr unsigned group = 32, levels = 8;

    namespace_image(shora_fs& fs, shape kind, unsigned count)
    {
        const auto add = [&](const std::string& name, std::uint64_t parent, bool directory)
        {
            const auto n = static_cast<std::uint32_t>(records.size());
            const shora_fs::attributes attrs{1000 + n, 20 + n % 7, directory ? 02750U : 0600U | (n & 077U)};
            auto file = directory ? fs.mkdir(name, parent, attrs) : fs.create(name, parent, attrs);
            check(
                file.ino == n + 2 && file.parent == parent && file.directory == directory && file.name == name
                    && file.attrs.uid == attrs.uid && file.attrs.gid == attrs.gid && file.attrs.mode == attrs.mode,
                "namespace creation"
            );
            directories += directory;
            name_bytes += name.size();
            records.push_back(std::move(file));
            return records.back().ino;
        };

        auto parent = shora_fs::root;
        for (unsigned i = 0; i < count; ++i)
        {
            if (kind == shape::nested && i % group == 0)
            {
                parent = add("branch-" + std::to_string(i / group), shora_fs::root, true);
                for (unsigned level = 1; level < levels; ++level)
                {
                    parent = add("dir", parent, true);
                }
            }
            const auto suffix = std::to_string(kind == shape::nested ? i % group : i);
            const auto name = kind == shape::long_names ? std::string(255 - suffix.size(), 'x') + suffix : "f" + suffix;
            add(name, parent, false);
        }
        // Keep the data workload fixed even in the zero-empty-file case.
        const auto sentinel = add("payload", parent, false);
        fs.write(sentinel, 0, byte_buffer(4_KiB, 0x57));
        records.back().size = records.back().allocated = 4_KiB;
        for (auto& file : records)
        {
            // Directories and the sentinel have acquired new timestamps.
            const auto info = require_value(fs.stat(file.ino), errc::corrupt, "missing created inode");
            check(
                info.attrs.uid == file.attrs.uid && info.attrs.gid == file.attrs.gid
                    && info.attrs.mode == file.attrs.mode,
                "unexpected permissions after population"
            );
            file.attrs = info.attrs;
        }
        const auto root = require_value(fs.stat(shora_fs::root), errc::corrupt, "missing root");
        check(root.directory, "bad root");
        root_attrs = root.attrs;
        fs.sync();
    }

    void verify(const shora_fs::bounded_reader& fs) const
    {
        check(fs.entry_count() == records.size(), "reader inode count");
        const auto root = fs.stat(shora_fs::root);
        check(root && root->directory && root->attrs == root_attrs, "reader root");
        std::size_t remaining = records.size();
        fs.visit(
            [&](const shora_fs::file& actual)
            {
                const auto& expected = records.at(--remaining);
                check(
                    actual.ino == expected.ino && actual.name == expected.name && actual.parent == expected.parent
                        && actual.directory == expected.directory && actual.size == expected.size
                        && actual.allocated == expected.allocated && actual.attrs == expected.attrs,
                    "reader entry"
                );
            }
        );
        check(!remaining, "reader omitted entries");
        for (const auto* expected : {&records.front(), &records.at(records.size() / 2), &records.back()})
        {
            const auto by_name = fs.lookup(expected->name, expected->parent);
            const auto by_id = fs.stat(expected->ino);
            check(
                by_name && by_name->ino == expected->ino && by_id && by_id->name == expected->name
                    && by_id->parent == expected->parent && by_id->attrs == expected->attrs,
                "reader lookup"
            );
            if (!expected->directory)
            {
                check(fs.read(expected->ino, 0, 4_KiB + 1) == byte_buffer(expected->size, 0x57), "reader data");
            }
        }
    }

    void verify(const shora_fs& fs) const
    {
        check(fs.format_version() == 3 && fs.entry_count() == records.size(), "recovered inode count");
        const auto root = fs.stat(shora_fs::root);
        check(root && root->directory && root->attrs == root_attrs, "root attributes changed");
        std::size_t listed = 0;
        const auto compare = [&](const shora_fs::file& actual)
        {
            const auto& expected = records.at(actual.ino - 2);
            check(
                actual.ino == expected.ino && actual.name == expected.name && actual.parent == expected.parent
                    && actual.directory == expected.directory && actual.size == expected.size
                    && actual.allocated == expected.allocated && actual.attrs == expected.attrs,
                "recovered inode, name or attributes changed"
            );
        };
        const auto list = [&](std::uint64_t ino)
        {
            const auto entries = fs.list(ino);
            std::string_view previous;
            for (const auto& file : entries)
            {
                check(file.parent == ino && previous < file.name, "misplaced or duplicate name");
                previous = file.name;
                compare(file);
                ++listed;
            }
        };
        list(shora_fs::root);
        for (const auto& file : records)
        {
            const auto entry = require_value(fs.lookup(file.name, file.parent), errc::corrupt, "name missing");
            const auto info = require_value(fs.stat(file.ino), errc::corrupt, "inode missing");
            check(entry.ino == file.ino && info.ino == file.ino, "namespace lookup mismatch");
            compare(entry);
            compare(info);
            if (file.directory)
            {
                list(file.ino);
            }
            else
            {
                check(fs.read(file.ino, 0, 4_KiB + 1) == byte_buffer(file.size, 0x57), "recovered file contents");
            }
        }
        check(listed == records.size(), "directory listing omitted records");
    }
};
} // namespace tau::shora::test
