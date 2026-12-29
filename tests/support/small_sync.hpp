#pragma once

#include <tau/shora/fs/shora_fs.hpp>
#include "v9.hpp"

namespace tau::shora::test
{
// One cold edit between two syncs. Keep the placement stream and the
// journal LSN reproducible by reopening the same durable seed each time.
struct small_sync
{
    enum class operation
    {
        overwrite,
        append,
        create
    };

    operation op;
    bool seal;
    byte_buffer original;
    std::size_t offset;
    byte_buffer payload;

    small_sync(operation kind, bool boundary, raid_config config)
        : op(kind)
        , seal(boundary)
        , original(config.data_members() * 64_KiB - (seal ? 4_KiB : 0) - (op == operation::append ? 3584 : 0))
        , offset(op == operation::append ? original.size() : 0)
        , payload(op == operation::append ? 512 : 4_KiB, 0xe3)
    {
        if (op == operation::overwrite)
        {
            std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Fixed workload.
            offset = (1 + rng() % (original.size() / 4_KiB - 2)) * 4_KiB;
        }
        for (std::size_t i = 0; i < original.size(); ++i)
        {
            original[i] = static_cast<std::uint8_t>(1 + i / 4_KiB);
        }
    }

    void seed(v9_rig& rig, unsigned version) const
    {
        array_options options;
        options.journal_bytes = 4_MiB;
        auto array = rig.create(8, 64_KiB, options);
        array->create_volume("files", 8);
        shora_fs fs(*array, "files", shora_fs::mode::format, 512, version);
        fs.write(fs.create("base").ino, 0, original);
        fs.sync();
    }

    void write(shora_fs& fs) const
    {
        const auto ino = op == operation::create ? fs.create("new").ino : fs.lookup("base").value().ino;
        fs.write(ino, offset, payload);
    }

    void verify(v9_rig& image, bool acknowledged) const
    {
        auto array = image.open(false);
        shora_fs fs(*array, "files", shora_fs::mode::check);
        const auto base = fs.lookup("base").value();
        const auto bytes = fs.read(base.ino, 0, base.size);
        const auto added = fs.lookup("new");
        if (op == operation::create)
        {
            check(bytes == original, "create changed the seeded file");
            if (!acknowledged && (!added || !added->size))
            {
                return;
            }
            check(added && fs.read(added->ino, 0, added->size) == payload, "lost or torn first write");
            return;
        }
        check(!added, "unexpected file after sync");
        auto edited = original;
        edited.resize(std::max(edited.size(), offset + payload.size()));
        std::ranges::copy(payload, std::span(edited).subspan(offset).begin());
        check(bytes == edited || (!acknowledged && bytes == original), "lost sync or torn edit");
    }
};
} // namespace tau::shora::test
