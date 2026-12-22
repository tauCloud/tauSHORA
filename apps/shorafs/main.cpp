// RFC 0025. Experimental foreground mount on regular-file members only.
#define FUSE_USE_VERSION 35 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/fs/shora_fs.hpp>

#include <array>
#include <cerrno>
#include <iostream>

#include <fcntl.h>
#include <unistd.h>

#include <fuse_lowlevel.h>

namespace
{
using namespace tau::shora;

struct mount_state
{
    shora_fs& fs;
    std::map<fuse_ino_t, unsigned> open;
};

template <class F>
void request(fuse_req_t req, F fn) noexcept
{
    try
    {
        fn(*static_cast<mount_state*>(fuse_req_userdata(req)));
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

struct stat attributes(fuse_ino_t ino, std::uint64_t size)
{
    struct stat out{};
    out.st_ino = ino;
    out.st_uid = getuid();
    out.st_gid = getgid();
    out.st_mode = ino == FUSE_ROOT_ID ? S_IFDIR | 0700 : S_IFREG | 0600;
    out.st_nlink = ino == FUSE_ROOT_ID ? 2 : 1;
    out.st_size = static_cast<off_t>(size);
    out.st_blksize = 4096;
    out.st_blocks = static_cast<blkcnt_t>((size + 4095) / 4096 * 8);
    return out;
}

fuse_entry_param entry(const shora_fs::file& f)
{
    fuse_entry_param e{};
    e.ino = f.ino;
    e.generation = 1;
    e.attr = attributes(f.ino, f.size);
    return e;
}

void getattr(fuse_req_t req, fuse_ino_t ino, fuse_file_info*)
{
    request(
        req,
        [&](mount_state& state)
        {
            if (ino == FUSE_ROOT_ID)
            {
                auto st = attributes(ino, 0);
                return fuse_reply_attr(req, &st, 0);
            }
            for (const auto& f : state.fs.list())
            {
                if (f.ino == ino)
                {
                    auto st = attributes(ino, f.size);
                    return fuse_reply_attr(req, &st, 0);
                }
            }
            return fuse_reply_err(req, ENOENT);
        }
    );
}

void release(mount_state& state, fuse_ino_t ino)
{
    auto it = state.open.find(ino);
    if (it != state.open.end() && !--it->second)
    {
        state.open.erase(it);
    }
}

fuse_lowlevel_ops operations()
{
    fuse_lowlevel_ops ops{};
    ops.lookup = [](fuse_req_t req, fuse_ino_t parent, const char* name)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (parent != FUSE_ROOT_ID)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                auto file = state.fs.lookup(name);
                if (!file)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                auto e = entry(*file);
                return fuse_reply_entry(req, &e);
            }
        );
    };
    ops.getattr = getattr;
    ops.setattr = [](fuse_req_t req, fuse_ino_t ino, struct stat* st, int flags, fuse_file_info* info)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (!(flags & FUSE_SET_ATTR_SIZE) || st->st_size != 0
                    || (flags & (FUSE_SET_ATTR_MODE | FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID)))
                {
                    fuse_reply_err(req, EOPNOTSUPP);
                    return;
                }
                state.fs.truncate_zero(ino);
                getattr(req, ino, info);
            }
        );
    };
    ops.readdir = [](fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, fuse_file_info*)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (ino != FUSE_ROOT_ID || off < 0)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                auto files = state.fs.list();
                files.insert(files.begin(), {{FUSE_ROOT_ID, 0, "."}, {FUSE_ROOT_ID, 0, ".."}});
                std::vector<char> buf(size);
                std::size_t used = 0;
                for (std::size_t i = off; i < files.size() && used < size; ++i)
                {
                    const auto& file = files[i];
                    auto st = attributes(file.ino, file.size);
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
                if (parent != FUSE_ROOT_ID)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                if (state.fs.lookup(name))
                {
                    return fuse_reply_err(req, EEXIST);
                }
                auto e = entry(state.fs.create(name));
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
                for (const auto& file : state.fs.list())
                {
                    if (file.ino != ino)
                    {
                        continue;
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
                return fuse_reply_err(req, ENOENT);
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
                    for (const auto& f : state.fs.list())
                    {
                        if (f.ino == ino)
                        {
                            off = static_cast<off_t>(f.size);
                        }
                    }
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
                if (parent != FUSE_ROOT_ID || other != parent)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                if (flags & ~RENAME_NOREPLACE)
                {
                    return fuse_reply_err(req, EOPNOTSUPP);
                }
                if (!state.fs.lookup(from))
                {
                    return fuse_reply_err(req, ENOENT);
                }
                auto victim = state.fs.lookup(to);
                if (victim && flags)
                {
                    return fuse_reply_err(req, EEXIST);
                }
                if (victim && victim->name != from && state.open.contains(victim->ino))
                {
                    return fuse_reply_err(req, EBUSY);
                }
                state.fs.rename(from, to);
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
                if (parent != FUSE_ROOT_ID)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                auto file = state.fs.lookup(name);
                if (!file)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                if (state.open.contains(file->ino))
                {
                    return fuse_reply_err(req, EBUSY);
                }
                state.fs.unlink(name);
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

void serve(shora_fs& fs, const char* directory)
{
    mount_state state{fs, {}};
    auto ops = operations();
    char name[] = "shorafs";
    char opt[] = "-odefault_permissions";
    std::array<char*, 3> argv{name, opt, nullptr};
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
        const int first = op == "mount" ? 4 : 3;
        require(
            (op == "mkfs" || op == "check" || op == "mount") && argc > first,
            errc::invalid,
            "usage: shorafs mkfs|check ID FILE... or shorafs mount ID DIRECTORY FILE..."
        );
        const bool writable = op != "check";
        std::vector<std::string> paths(argv + first, argv + argc);
        auto devices = open_zoned_files(paths, writable);
        stripe_array array(checkpoint_store::assemble(devices.metadata, writable), devices.data);
        {
            shora_fs fs(
                array,
                argv[2],
                op == "mkfs" ? shora_fs::mode::format
                : writable   ? shora_fs::mode::mount
                             : shora_fs::mode::check
            );
            if (op == "mount")
            {
                serve(fs, argv[3]);
            }
            if (writable)
            {
                fs.sync();
            }
            else
            {
                std::cout << "shoraFS check passed, files=" << fs.list().size() << '\n';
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
