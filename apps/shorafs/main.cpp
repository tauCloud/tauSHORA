// RFC 0026 and 0027. Experimental foreground mount on file or Linux HM-SMR members.
#define FUSE_USE_VERSION 35 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <tau/shora/cache/direct_file.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/fs/control.hpp>
#include <tau/shora/fs/maintenance.hpp>
#include <tau/shora/io/engine.hpp>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <iostream>

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <fuse_lowlevel.h>

namespace
{
using namespace tau::shora;

struct mount_state
{
    shora_fs& fs;
    fs_maintenance maintenance;
    std::map<fuse_ino_t, unsigned> open;
    std::map<std::uint64_t, std::vector<shora_fs::file>> listings;
    std::uint64_t handle = 0;
};

template <class F>
void request(fuse_req_t req, F fn) noexcept
{
    try
    {
        auto& state = *static_cast<mount_state*>(fuse_req_userdata(req));
        const auto hold = state.maintenance.acquire();
        fn(state);
    }
    catch (const error& e)
    {
        int code = EIO;
        switch (e.code)
        {
            case errc::no_space:
                code = ENOSPC;
                break;
            case errc::bounds:
                code = EFBIG;
                break;
            case errc::invalid:
                code = EINVAL;
                break;
            case errc::resource:
                code = EBUSY;
                break;
            case errc::read_only:
                code = EROFS;
                break;
            default:
                break;
        }
        fuse_reply_err(req, code);
    }
    catch (...)
    {
        fuse_reply_err(req, EIO);
    }
}

struct stat attributes(const shora_fs::file& f)
{
    struct stat out{};
    out.st_ino = f.ino;
    out.st_uid = getuid();
    out.st_gid = getgid();
    out.st_mode = f.directory ? S_IFDIR | 0700 : S_IFREG | 0600;
    out.st_nlink = f.directory ? 2 : 1;
    out.st_size = static_cast<off_t>(f.size);
    out.st_blksize = 4096;
    out.st_blocks = static_cast<blkcnt_t>(f.allocated / 512);
    return out;
}

fuse_entry_param entry(const shora_fs::file& f)
{
    fuse_entry_param e{};
    e.ino = f.ino;
    e.generation = 1;
    e.attr = attributes(f);
    return e;
}

void reply_attributes(mount_state& state, fuse_req_t req, fuse_ino_t ino)
{
    if (auto file = state.fs.stat(ino))
    {
        auto st = attributes(*file);
        fuse_reply_attr(req, &st, 0);
        return;
    }
    fuse_reply_err(req, ENOENT);
}

void release(mount_state& state, fuse_ino_t ino)
{
    auto it = state.open.find(ino);
    if (it != state.open.end() && !--it->second)
    {
        state.open.erase(it);
    }
}

fs_control control(shora_fs& fs, fuse_ino_t ino, const fs_control& in)
{
    using op = fs_control::operation;
    using action = shora_fs::selection;
    auto file = fs.stat(ino);
    require(in.version == 1 && file && !file->directory, errc::invalid, "invalid control request");
    std::optional<std::uint64_t> length;
    if (in.length != UINT64_MAX)
    {
        length = in.length;
    }
    if (in.action == op::stats || in.action == op::collect || in.action == op::drop)
    {
        require(!in.offset && !length, errc::invalid, "unexpected range");
    }
    switch (in.action)
    {
        case op::stats:
            break;
        case op::prefetch:
            fs.cache_file(ino, action::prefetch, in.offset, length);
            break;
        case op::pin:
            fs.cache_file(ino, action::pin, in.offset, length);
            break;
        case op::unpin:
            fs.cache_file(ino, action::unpin, in.offset, length);
            break;
        case op::drop:
            fs.cache_file(ino, action::drop);
            break;
        case op::collect:
            fs.collect_batch();
            break;
        default:
            throw error(errc::invalid, "unknown filesystem operation");
    }
    auto c = fs.cache_stats();
    auto s = fs.stats();
    return {
        1,
        in.action,
        in.offset,
        in.length,
        c.capacity_bytes,
        c.resident_bytes,
        c.pinned_bytes,
        c.hits,
        c.misses,
        c.promotions,
        s.capacity,
        s.live,
        s.written,
        s.reserve,
        s.resets,
        s.relocated,
        s.reclaimed
    };
}

std::uint64_t number(std::string_view arg)
{
    std::uint64_t n = 0;
    auto [ptr, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), n);
    require(ec == std::errc{} && ptr == arg.data() + arg.size(), errc::invalid, "expected unsigned decimal bytes");
    return n;
}

int client(int argc, char** argv)
{
    using op = fs_control::operation;
    bool gc = std::string_view(argv[1]) == "gc";
    require(
        gc ? argc == 3 : argc == 4 || argc == 6,
        errc::invalid,
        "usage: shorafs gc FILE or shorafs cache ACTION FILE [OFFSET LENGTH]"
    );
    fs_control msg;
    if (gc)
    {
        msg.action = op::collect;
    }
    else
    {
        const std::map<std::string_view, op> actions{
            {"pin", op::pin},
            {"unpin", op::unpin},
            {"prefetch", op::prefetch},
            {"drop", op::drop},
            {"stats", op::stats}
        };
        require(actions.contains(argv[2]), errc::invalid, "expected pin, unpin, prefetch, drop or stats");
        msg.action = actions.at(argv[2]);
        if (argc == 6)
        {
            require(msg.action != op::drop && msg.action != op::stats, errc::invalid, "unexpected range");
            msg.offset = number(argv[4]);
            msg.length = number(argv[5]);
            require(msg.length != UINT64_MAX, errc::invalid, "reserved length");
        }
    }
    int fd = ::open(argv[gc ? 2 : 3], O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
    {
        throw std::system_error(errno, std::generic_category(), "open mounted file");
    }
    struct statfs mounted{};
    struct stat file{};
    if (::fstatfs(fd, &mounted) || mounted.f_type != FUSE_SUPER_MAGIC || ::fstat(fd, &file) || !S_ISREG(file.st_mode))
    {
        ::close(fd);
        throw error(errc::invalid, "expected regular file on a shoraFS mount");
    }
    int rc = ::ioctl(fd, fs_ioctl, &msg);
    int code = errno;
    ::close(fd);
    if (rc < 0)
    {
        throw std::system_error(code, std::generic_category(), "shoraFS ioctl");
    }
    std::cout << R"({"capacity":)" << msg.capacity << R"(,"resident":)" << msg.resident << R"(,"pinned":)" << msg.pinned
              << R"(,"hits":)" << msg.hits << R"(,"misses":)" << msg.misses << R"(,"promotions":)" << msg.promotions
              << R"(,"volume":)" << msg.volume << R"(,"live":)" << msg.live << R"(,"written":)" << msg.written
              << R"(,"reserve":)" << msg.reserve << R"(,"resets":)" << msg.resets << R"(,"relocated":)" << msg.relocated
              << R"(,"reclaimed":)" << msg.reclaimed << "}\n";
    return 0;
}

fuse_lowlevel_ops operations()
{
    fuse_lowlevel_ops ops{};
    ops.ioctl = [](fuse_req_t req,
                   fuse_ino_t ino,
                   unsigned cmd,
                   void*,
                   fuse_file_info*,
                   unsigned flags,
                   const void* data,
                   size_t size,
                   size_t out)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (cmd != fs_ioctl || (flags & FUSE_IOCTL_UNRESTRICTED))
                {
                    return fuse_reply_err(req, ENOTTY);
                }
                if (size != sizeof(fs_control) || out != sizeof(fs_control))
                {
                    return fuse_reply_err(req, EINVAL);
                }
                fs_control input;
                std::memcpy(&input, data, sizeof(input));
                auto result = control(state.fs, ino, input);
                return fuse_reply_ioctl(req, 0, &result, sizeof(result));
            }
        );
    };
    ops.lookup = [](fuse_req_t req, fuse_ino_t parent, const char* name)
    {
        request(
            req,
            [&](mount_state& state)
            {
                auto file = state.fs.lookup(name, parent);
                if (!file)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                auto e = entry(*file);
                return fuse_reply_entry(req, &e);
            }
        );
    };
    ops.getattr = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info*)
    { request(req, [&](mount_state& state) { reply_attributes(state, req, ino); }); };
    ops.setattr = [](fuse_req_t req, fuse_ino_t ino, struct stat* st, int flags, fuse_file_info*)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (!(flags & FUSE_SET_ATTR_SIZE) || st->st_size < 0
                    || (flags & (FUSE_SET_ATTR_MODE | FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID)))
                {
                    fuse_reply_err(req, EOPNOTSUPP);
                    return;
                }
                state.fs.truncate(ino, st->st_size);
                reply_attributes(state, req, ino);
            }
        );
    };
    ops.mkdir = [](fuse_req_t req, fuse_ino_t parent, const char* name, mode_t)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (state.fs.lookup(name, parent))
                {
                    return fuse_reply_err(req, EEXIST);
                }
                auto e = entry(state.fs.mkdir(name, parent));
                return fuse_reply_entry(req, &e);
            }
        );
    };
    ops.rmdir = [](fuse_req_t req, fuse_ino_t parent, const char* name)
    {
        request(
            req,
            [&](mount_state& state)
            {
                auto f = state.fs.lookup(name, parent);
                if (!f)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                if (!f->directory)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                if (!state.fs.list(f->ino).empty())
                {
                    return fuse_reply_err(req, ENOTEMPTY);
                }
                state.fs.rmdir(name, parent);
                return fuse_reply_err(req, 0);
            }
        );
    };
    ops.opendir = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                auto self = state.fs.stat(ino);
                if (!self)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                if (!self->directory)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                // Per-open snapshots keep getdents offsets stable across renames.
                auto files = state.fs.list(ino);
                files.insert(files.begin(), {{ino, 0, ".", ino, true}, {self->parent, 0, "..", ino, true}});
                fi->fh = ++state.handle;
                state.listings.emplace(fi->fh, std::move(files));
                int rc = fuse_reply_open(req, fi);
                if (rc < 0)
                {
                    state.listings.erase(fi->fh);
                }
                return rc;
            }
        );
    };
    ops.releasedir = [](fuse_req_t req, fuse_ino_t, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                state.listings.erase(fi->fh);
                fuse_reply_err(req, 0);
            }
        );
    };
    ops.readdir = [](fuse_req_t req, fuse_ino_t, size_t size, off_t off, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (off < 0)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                const auto& files = state.listings.at(fi->fh);
                std::vector<char> buf(size);
                std::size_t used = 0;
                for (std::size_t i = off; i < files.size() && used < size; ++i)
                {
                    const auto& file = files[i];
                    auto st = attributes(file);
                    auto n = fuse_add_direntry(req, buf.data() + used, size - used, file.name.c_str(), &st, i + 1);
                    if (n > size - used)
                    {
                        break;
                    }
                    used += n;
                }
                return fuse_reply_buf(req, buf.data(), used);
            }
        );
    };
    ops.create = [](fuse_req_t req, fuse_ino_t parent, const char* name, mode_t, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (state.fs.lookup(name, parent))
                {
                    return fuse_reply_err(req, EEXIST);
                }
                auto e = entry(state.fs.create(name, parent));
                fi->direct_io = 1;
                ++state.open[e.ino];
                int rc = fuse_reply_create(req, &e, fi);
                if (rc < 0)
                {
                    release(state, e.ino);
                }
                return rc;
            }
        );
    };
    ops.open = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                auto file = state.fs.stat(ino);
                if (!file)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                if (file->directory)
                {
                    return fuse_reply_err(req, EISDIR);
                }
                if (fi->flags & O_TRUNC)
                {
                    state.fs.truncate_zero(ino);
                }
                fi->direct_io = 1;
                ++state.open[ino];
                int rc = fuse_reply_open(req, fi);
                if (rc < 0)
                {
                    release(state, ino);
                }
                return rc;
            }
        );
    };
    ops.release = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info*)
    {
        request(
            req,
            [&](mount_state& state)
            {
                release(state, ino);
                fuse_reply_err(req, 0);
            }
        );
    };
    ops.read = [](fuse_req_t req, fuse_ino_t ino, size_t n, off_t off, fuse_file_info*)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (off < 0)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                auto bytes = state.fs.read(ino, off, n);
                return fuse_reply_buf(req, reinterpret_cast<const char*>(bytes.data()), bytes.size());
            }
        );
    };
    ops.write = [](fuse_req_t req, fuse_ino_t ino, const char* buf, size_t n, off_t off, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (off < 0)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                if (fi->flags & O_APPEND)
                {
                    auto f = state.fs.stat(ino);
                    if (!f)
                    {
                        return fuse_reply_err(req, ENOENT);
                    }
                    off = static_cast<off_t>(f->size);
                }
                state.fs.write(ino, off, {reinterpret_cast<const std::uint8_t*>(buf), n});
                if (fi->flags & (O_SYNC | O_DSYNC))
                {
                    state.fs.sync();
                }
                return fuse_reply_write(req, n);
            }
        );
    };
    ops.rename =
        [](fuse_req_t req, fuse_ino_t parent, const char* from, fuse_ino_t other, const char* to, unsigned flags)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (flags & ~RENAME_NOREPLACE)
                {
                    return fuse_reply_err(req, EOPNOTSUPP);
                }
                auto source = state.fs.lookup(from, parent);
                if (!source)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                auto victim = state.fs.lookup(to, other);
                if (victim && flags)
                {
                    return fuse_reply_err(req, EEXIST);
                }
                if (victim && victim->ino != source->ino)
                {
                    if (victim->directory != source->directory)
                    {
                        return fuse_reply_err(req, victim->directory ? EISDIR : ENOTDIR);
                    }
                    if (victim->directory && !state.fs.list(victim->ino).empty())
                    {
                        return fuse_reply_err(req, ENOTEMPTY);
                    }
                    if (state.open.contains(victim->ino))
                    {
                        return fuse_reply_err(req, EBUSY);
                    }
                }
                state.fs.rename(from, to, parent, other);
                return fuse_reply_err(req, 0);
            }
        );
    };
    ops.unlink = [](fuse_req_t req, fuse_ino_t parent, const char* name)
    {
        request(
            req,
            [&](mount_state& state)
            {
                auto file = state.fs.lookup(name, parent);
                if (!file)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                if (file->directory)
                {
                    return fuse_reply_err(req, EISDIR);
                }
                if (state.open.contains(file->ino))
                {
                    return fuse_reply_err(req, EBUSY);
                }
                state.fs.unlink(name, parent);
                return fuse_reply_err(req, 0);
            }
        );
    };
    ops.fsync = [](fuse_req_t req, fuse_ino_t, int, fuse_file_info*)
    {
        request(
            req,
            [&](mount_state& state)
            {
                state.fs.sync();
                fuse_reply_err(req, 0);
            }
        );
    };
    ops.fsyncdir = ops.fsync;
    return ops;
}

zoned_file_set open_members(
    const std::vector<std::string>& paths,
    bool physical,
    bool writable,
    bool scheduled = false,
    bool merge = false,
    file_writeback_options writeback = {}
)
{
    if (!physical)
    {
        return open_zoned_files(paths, writable, scheduled, merge, writeback);
    }
    zoned_file_set result;
    for (const auto& path : paths)
    {
        auto member = linux_zoned_device::open(path, writable);
        result.metadata.push_back(member->metadata());
        result.data.push_back(std::move(member));
    }
    return result;
}

void serve(shora_fs& fs, const char* directory)
{
    mount_state state{fs, fs_maintenance(fs), {}, {}};
    auto ops = operations();
    char name[] = "shorafs";
    char opt[] = "-odefault_permissions";
    char ro[] = "-odefault_permissions,ro";
    std::array<char*, 3> argv{name, fs.writable() ? opt : ro, nullptr};
    fuse_args args = FUSE_ARGS_INIT(2, argv.data());
    std::unique_ptr<fuse_session, decltype(&fuse_session_destroy)> session(
        fuse_session_new(&args, &ops, sizeof(ops), &state),
        fuse_session_destroy
    );
    fuse_opt_free_args(&args);
    require(session && !fuse_set_signal_handlers(session.get()), errc::io, "FUSE initialization failed");
    const auto mounted = fuse_session_mount(session.get(), directory) == 0;
    const auto result = mounted ? fuse_session_loop(session.get()) : -1;
    if (mounted)
    {
        fuse_session_unmount(session.get());
    }
    fuse_remove_signal_handlers(session.get());
    require(result == 0, errc::io, "FUSE mount or request loop failed");
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string_view op = argc > 1 ? argv[1] : "";
        if (op == "cache" || op == "gc")
        {
            return client(argc, argv);
        }
        int first = op == "mount" ? 4 : 3;
        std::size_t cache_bytes = 16_MiB;
        bool automatic = true;
        bool merge_flushes = false;
        bool batch_appends = false;
        bool pipeline = false;
        bool pace_resets = false;
        file_writeback_options writeback;
        std::string tier;
        std::string scratch;
        std::uint64_t scratch_bytes = 0;
        bool physical = false;
        bool direct = false;
        bool no_stripes = false;
        std::uint32_t pages = 0;
        while (first < argc && std::string_view(argv[first]).starts_with("--"))
        {
            std::string_view option = argv[first++];
            if (option == "--linux")
            {
                physical = true;
            }
            else if (op == "mkfs" && option == "--metadata-pages" && first < argc)
            {
                auto value = number(argv[first++]);
                require(value && value <= UINT32_MAX, errc::invalid, "invalid metadata page count");
                pages = static_cast<std::uint32_t>(value);
            }
            else if (op != "mount")
            {
                throw error(errc::invalid, "invalid member option");
            }
            else if (option == "--batch-appends" || option == "--pipeline-writes")
            {
                require(!per_request_durability, errc::invalid, "batching requires write-back mode");
                batch_appends = true;
                pipeline = pipeline || option == "--pipeline-writes";
            }
            else if (option == "--stage" && first + 1 < argc)
            {
                require(!per_request_durability && scratch.empty(), errc::invalid, "staging requires write-back mode");
                scratch = argv[first++];
                scratch_bytes = number(argv[first++]);
                require(!scratch.empty() && scratch_bytes, errc::invalid, "expected new staging path and bytes");
            }
            else if (option == "--tier-direct")
            {
                direct = true;
            }
            else if (option == "--no-stripe-cache")
            {
                no_stripes = true;
            }
            else if (option == "--manual-only")
            {
                automatic = false;
            }
            else if (option == "--pace-resets")
            {
                pace_resets = true;
            }
            else if (option == "--early-writeback")
            {
                writeback.early = true;
            }
            else if (option == "--merge-flushes")
            {
                merge_flushes = true;
            }
            else if (option == "--cache-bytes" && first < argc)
            {
                cache_bytes = number(argv[first++]);
            }
            else if (option == "--tier" && first < argc)
            {
                tier = argv[first++];
            }
            else
            {
                throw error(errc::invalid, "unknown or incomplete mount option");
            }
        }
        require(!direct || !tier.empty(), errc::invalid, "--tier-direct requires --tier");
        require(!physical || (!merge_flushes && !writeback.early), errc::invalid, "file-only writeback options");
        require(scratch.empty() || scratch != tier, errc::invalid, "read and write caches need distinct files");
        require(
            (op == "mkfs" || op == "check" || op == "mount") && argc > first,
            errc::invalid,
            "usage: shorafs mkfs ID [--linux] [--metadata-pages N] MEMBERS... or shorafs check ID [--linux] MEMBERS... "
            "or shorafs mount ID "
            "DIRECTORY [--linux] [--tier FILE] [--tier-direct] [--stage NEW_FILE BYTES] "
            "[--batch-appends|--pipeline-writes] "
            "[--pace-resets] MEMBERS..."
        );
        const bool writable = op != "check";
        std::vector<std::string> paths(argv + first, argv + argc);
        if (op == "mount")
        {
            // Discover legacy media on a read-only assembly so that even
            // closing a volume with a pending v1 journal cannot rewrite it.
            auto probe = open_members(paths, physical, false);
            stripe_array source(checkpoint_store::assemble(probe.metadata, false), probe.data);
            auto bytes = unframe(source.index_context("fs/" + std::string(argv[2])));
            decoder header{bytes};
            require(header.string() == "shoraFS", errc::corrupt, "missing shoraFS header");
            if (header.u32() == 1)
            {
                shora_fs legacy(source, argv[2], shora_fs::mode::check);
                serve(legacy, argv[3]);
                return 0;
            }
        }
        auto devices = open_members(paths, physical, writable, op == "mount", merge_flushes, writeback);
        array_options options;
        if (writable && op == "mount")
        {
            if (no_stripes)
            {
                options.stripe_cache_bytes = 0;
            }
            options.deferred_reset_limit = 8;
            options.schedule_reclamation = true;
            options.pace_resets = pace_resets;
            options.io = std::make_shared<io::engine>(physical ? io::backend::automatic : io::backend::threads);
        }
        stripe_array array(checkpoint_store::assemble(devices.metadata, writable), devices.data, options);
        if (physical && writable)
        {
            while (!array.prepare_index_step())
            {
            }
        }
        {
            shora_fs fs(
                array,
                argv[2],
                op == "mkfs" ? shora_fs::mode::format
                : writable   ? shora_fs::mode::mount
                             : shora_fs::mode::check,
                pages
            );
            if (op == "mount")
            {
                std::shared_ptr<record_cache> external;
                if (direct)
                {
                    external = record_cache::open(std::make_shared<direct_cache_file>(tier));
                }
                else if (!tier.empty())
                {
                    try
                    {
                        external = record_cache::open(file_device::open(tier, true));
                    }
                    catch (const error& e)
                    {
                        std::cerr << "Ignoring unavailable clean cache file: " << e.what() << '\n';
                    }
                }
                fs.configure_cache(cache_bytes, automatic, external);
                if (!scratch.empty())
                {
                    fs.enable_staging(direct_cache_file::create_scratch(scratch, scratch_bytes));
                }
                if (batch_appends)
                {
                    fs.enable_append_batching(pipeline);
                }
                serve(fs, argv[3]);
                fs.sync();
                auto s = fs.staging_stats();
                auto p = fs.stats();
                const auto io = array.concurrency_stats();
                auto r = external ? external->stats() : record_cache::statistics{};
                std::cerr << R"({"dirty":)" << s.dirty << R"(,"peak":)" << s.peak << R"(,"staged":)" << s.staged
                          << R"(,"replaced":)" << s.replaced << R"(,"bypass":)" << s.bypass << R"(,"dirty_hits":)"
                          << s.hits << R"(,"drained":)" << s.drained << R"(,"runs":)" << s.runs << R"(,"proactive":)"
                          << s.proactive << R"(,"pressure":)" << s.pressure << R"(,"failures":)" << s.failures
                          << R"(,"filled":)" << s.filled << R"(,"bypass_overwrites":)" << s.bypass_overwrites
                          << R"(,"packed_runs":)" << s.packed_runs << R"(,"packed_ranges":)" << s.packed_ranges
                          << R"(,"pipelined":)" << io.pipelined << R"(,"budget_waits":)" << io.budget_waits
                          << R"(,"checkpoints":)" << io.full_checkpoints << R"(,"checkpoint_max_ns":)"
                          << io.max_checkpoint_ns << R"(,"slot_reads":)" << s.slot_reads << R"(,"slot_writes":)"
                          << s.slot_writes << R"(,"proactive_bytes":)" << s.proactive_bytes << R"(,"threshold":)"
                          << s.threshold << R"(,"cost_ns_per_mib":)" << s.cost_ns_per_mib << R"(,"paced":)" << s.paced
                          << R"(,"gc_early_slices":)" << p.early_slices << R"(,"gc_partial_slices":)"
                          << p.partial_slices << R"(,"gc_loans":)" << p.loans << R"(,"gc_partial_loans":)"
                          << p.partial_loans << R"(,"gc_borrowed_bytes":)" << p.borrowed_bytes
                          << R"(,"gc_sync_blocking":)" << p.sync_blocking << R"(,"gc_blocking_request":)"
                          << p.blocking_request << R"(,"gc_blocking_free":)" << p.blocking_free
                          << R"(,"gc_blocking_tail":)" << p.blocking_tail << R"(,"gc_blocking_moved":)"
                          << p.blocking_moved << R"(,"gc_slices":)" << p.slices << R"(,"gc_assists":)" << p.assists
                          << R"(,"gc_yields":)" << p.yields << R"(,"gc_slice_max_us":)" << p.slice_max_us
                          << R"(,"gc_blocking":)" << p.blocking_gc << R"(,"gc_blocking_max_us":)" << p.blocking_max_us
                          << R"(,"gc_read_us":)" << p.gc_read_us << R"(,"gc_publish_us":)" << p.gc_publish_us
                          << R"(,"capacity":)" << s.capacity << R"(,"resets":)" << p.resets << R"(,"relocated":)"
                          << p.relocated << R"(,"overwrite_calls":)" << p.overwrite_calls << R"(,"overwrite_batches":)"
                          << p.overwrite_batches << R"(,"overwrite_bytes":)" << p.overwrite_bytes << R"(,"gc_move_us":)"
                          << p.move_us << R"(,"gc_barrier_us":)" << p.barrier_us << R"(,"gc_reset_us":)" << p.reset_us
                          << R"(,"gc_publications":)" << p.packed_writes << R"(,"append_calls":)" << p.append_calls
                          << R"(,"append_batches":)" << p.append_batches << R"(,"append_bytes":)" << p.append_bytes
                          << R"(,"syncs":)" << p.syncs << R"(,"drain_ns":)" << p.drain_ns << R"(,"barrier_ns":)"
                          << p.barrier_ns << R"(,"max_drain_ns":)" << p.max_drain_ns << R"(,"max_barrier_ns":)"
                          << p.max_barrier_ns << R"(,"tier_hits":)" << r.hits << R"(,"tier_writes":)" << r.writes
                          << R"(,"tier_errors":)" << r.errors << R"(,"tier_corrupt":)" << r.corrupt << "}\n";
            }
            else if (fs.writable())
            {
                fs.sync();
            }
            else if (op == "check")
            {
                std::cout << "shoraFS check passed, entries=" << fs.entry_count() << '\n';
            }
        }
        if (writable)
        {
            array.close();
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << "shorafs: " << e.what() << '\n';
        return 1;
    }
}
