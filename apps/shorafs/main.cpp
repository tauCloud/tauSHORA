// RFC 0026 and 0027. Experimental foreground mount on file or Linux HM-SMR members.
#define FUSE_USE_VERSION 312 // NOLINT(readability-identifier-naming) Required by libfuse.
#include <tau/shora/cache/direct_file.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/fs/control.hpp>
#include <tau/shora/fs/maintenance.hpp>
#include <tau/shora/fs/read_ahead.hpp>
#include <tau/shora/io/engine.hpp>
#include "../common/scrub_json.hpp"
#include "admin.hpp"
#include "attributes.hpp"
#include "band_close.hpp"
#include "fair_requests.hpp"
#include "file_refs.hpp"
#include "history.hpp"
#include "kernel_cache.hpp"
#include "logged_mount.hpp"
#include "member_stats.hpp"
#include "request_stats.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <sstream>
#include <utility>

#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fuse.h>
#include <linux/magic.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <fuse_lowlevel.h>

namespace
{
using namespace tau::shora;

using cli::band_close_mode;
using cli::monotonic_ns;

template <class Fs>
struct session_state
{
    static constexpr bool logged = std::is_same_v<Fs, cli::logged_mount>;
    using owner = std::conditional_t<logged, cli::log_maintenance, fs_maintenance>;
    Fs& fs;
    owner maintenance;
    const stripe_array* array = nullptr;
    cli::fs_admin* admin = nullptr;
    fuse_session* session = nullptr;
    cli::history_control history{};
    cli::file_refs refs{};
    std::atomic<bool> retry_reclaim = false;
    fs_read_ahead window;
    cli::fair_requests* fair = nullptr;
    cli::fair_requests large_reads{};
    cli::request_stats* stats = nullptr;
    bool parallel_reads = false;
    bool queued_only = false;
    std::atomic<unsigned> readers{};
    std::uint64_t handle = 0;
    bool trace = false;
    bool kernel_cache = false;
    bool parallel_direct = false;
    bool allow_no_open = false;
    bool no_open = false;
    bool no_opendir = false;
    fuse_ino_t shared_directory = 0;
    cli::directory_cache directories{};
    bool uring = false;
    cli::attribute_replies* replies = nullptr;

    static constexpr double lifetime = 1;

    bool cached_directories() const
    {
        return logged && kernel_cache && fs.writable();
    }

    void changing(fuse_ino_t ino)
    {
        if (cached_directories())
        {
            directories.invalidate(session, ino);
        }
    }

    double attribute_timeout(const shora_fs::file& file) const
    {
        if (!kernel_cache)
        {
            return 0;
        }
        // Linux expires size, blocks and times on write, but not necessarily
        // mode. Neither a background drain nor one inside another callback
        // has a corresponding VFS operation on this inode.
        if (fs.writable() && !file.directory && ((file.attrs.mode & 06000U) || fs.pending_data(file.ino)))
        {
            return 0;
        }
        return lifetime;
    }

    // FALLOCATE and COPY_FILE_RANGE carry handles but no open flags.
    static constexpr std::uint64_t synchronous = 1ULL << 63;

    void open_file(fuse_ino_t ino, fuse_file_info* fi)
    {
        fi->fh = ++handle;
        if (fi->flags & (O_SYNC | O_DSYNC))
        {
            fi->fh |= synchronous;
        }
        // Normally leave O_DIRECT to Linux's IOCB_DIRECT path. With
        // parallel writes, exclude live cached handles and drop old pages.
        const bool direct = parallel_direct && (fi->flags & O_DIRECT);
        fi->direct_io = !kernel_cache || direct;
        fi->keep_cache = kernel_cache && !direct && !(fi->flags & O_TRUNC);
#if FUSE_VERSION >= 315
        fi->parallel_direct_writes = direct;
#endif
        // CREATE still supplies a handle with known flags. Older kernels
        // can suppress even its RELEASE after the first OPEN gets ENOSYS.
        // The CREATE lookup alone pins this inode in no-open mode.
        if (!no_open)
        {
            refs.add_open(ino, direct);
        }
    }

    // A logged request can yield the guard while waiting for space or
    // a group. Keep the start of its trace on this callback thread.
    static inline thread_local std::uint64_t entered = 0, acquired = 0;
    static inline thread_local shora_fs::statistics before{};

    void start_trace(std::uint64_t start)
    {
        if (trace)
        {
            entered = start;
            acquired = monotonic_ns();
            before = fs.work_counters();
        }
    }

    void finish(fuse_req_t req, char op) const
    {
        if (!trace)
        {
            return;
        }
        const auto done = monotonic_ns();
        const auto after = fs.work_counters();
        const auto gc = [](const auto& s) { return s.move_us + s.barrier_us + s.reset_us; };
        std::printf(
            "IO %d %c %llu %llu %llu %llu %llu %llu %llu %llu\n",
            fuse_req_ctx(req)->pid,
            op,
            static_cast<unsigned long long>(entered),
            static_cast<unsigned long long>(acquired),
            static_cast<unsigned long long>(done),
            static_cast<unsigned long long>(gc(after) - gc(before)),
            static_cast<unsigned long long>(after.blocking_gc - before.blocking_gc),
            static_cast<unsigned long long>(after.slices - before.slices),
            static_cast<unsigned long long>(after.drain_ns - before.drain_ns),
            static_cast<unsigned long long>(after.barrier_ns - before.barrier_ns)
        );
    }
};

enum class interruption
{
    allowed,
    finish_close
};

void reclaim_unlinked(auto& state) noexcept;

struct page_write
{
    std::span<const std::uint8_t> source;
    fuse_ino_t ino;
    off_t offset;
    const write_log::prepared_page* prepared = nullptr;
    bool reply = false;
};

struct read_range
{
    fuse_ino_t ino = 0;
    off_t offset = 0;
    std::size_t length = 0;
};

// Instantiate the same FUSE operations for ordinary and logged volumes.
template <class State>
struct callbacks
{
    template <cli::request_op op = cli::request_op::other, class F>
    static void request(
        fuse_req_t req,
        F fn,
        bool writes = false,
        interruption policy = interruption::allowed,
        read_range range = {},
        page_write* page = nullptr
    ) noexcept;
    static void create_file(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, fuse_file_info* fi);
    template <bool plus>
    static void read_directory(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, fuse_file_info* fi);
    static fuse_lowlevel_ops operations(bool plus);
};

template <class State>
template <cli::request_op op, class F>
void callbacks<
    State>::request(fuse_req_t req, F fn, bool writes, interruption policy, read_range range, page_write* page) noexcept
{
    auto& state = *static_cast<State*>(fuse_req_userdata(req));
    auto* stats = op == cli::request_op::other ? nullptr : state.stats;
    if (op >= cli::request_op::lookup && stats && !stats->profiling())
    {
        stats = nullptr;
    }
    const auto entered = state.trace || stats ? monotonic_ns() : 0;
    auto* fair = state.fair;
    if constexpr (State::logged && op == cli::request_op::read)
    {
        // Keep a returning reader behind older large requests.
        if (!fair && state.parallel_reads && range.length >= 128_KiB)
        {
            fair = &state.large_reads;
        }
    }
    cli::request_timer timer{stats, op, {entered, fair ? 0 : entered}};
    auto& sample = timer.sample;
    auto* profile = op < cli::request_op::lookup && stats && stats->profiling() ? stats : nullptr;
#if FUSE_VERSION >= 318
    if (stats)
    {
        // Before any reply. Negotiation alone does not establish which
        // transport actually delivered this particular callback.
        sample.uring = fuse_req_is_uring(req);
    }
#endif
    const auto reject = [&](int code)
    {
        sample.code = code;
        sample.reply = fuse_reply_err(req, code);
        return sample.reply;
    };
    try
    {
        const auto interrupted = [&] { return policy == interruption::allowed && fuse_req_interrupted(req); };
        const auto head = [&]
        {
            if (stats)
            {
                sample.head = monotonic_ns();
            }
        };
        const auto acquire = [&](const auto& on_head)
        {
            const auto before = profile ? profile->turns() : 0;
            if constexpr (State::logged && op == cli::request_op::sync)
            {
                on_head();
                return state.maintenance.acquire(true);
            }
            const auto enter = [&](auto& owner)
            { return fair ? fair->acquire(owner, interrupted, on_head) : owner.acquire(); };
            std::unique_lock<std::mutex> guard;
            if constexpr (State::logged && op == cli::request_op::write)
            {
                cli::log_maintenance::write_queue queue{state.maintenance};
                guard = enter(queue);
            }
            else if constexpr (
                State::logged
                && (op == cli::request_op::read || op == cli::request_op::getattr || op == cli::request_op::lookup
                    || op == cli::request_op::statfs)
            )
            {
                cli::log_maintenance::observation view{state.maintenance};
                guard = enter(view);
            }
            else
            {
                guard = enter(state.maintenance);
            }
            if (profile && guard.owns_lock())
            {
                sample.intervening += profile->acquired_since(before);
            }
            return guard;
        };
        constexpr bool prepare = State::logged && op == cli::request_op::write;
        std::conditional_t<prepare, std::optional<write_log::prepared_page>, std::nullptr_t> prepared{};
        if constexpr (prepare)
        {
            if (page->source.size() == 4_KiB && page->offset >= 0 && !(page->offset % 4_KiB))
            {
                const auto* queued = cli::combining ? cli::combining->image : nullptr;
                page->prepared = queued ? queued : &prepared.emplace(page->source, page->ino, page->offset);
            }
        }
        auto hold = acquire(head);
        if (!hold.owns_lock())
        {
            timer.stop();
            reject(EINTR);
            return;
        }
        const cli::request_timer::scope timing{timer};
        if (stats)
        {
            sample.locked = sample.ready = monotonic_ns();
        }
        if (writes && state.fs.writable())
        {
            // Enrollment can release hold. Wait before resolving a handle
            // or taking any references into the inode graph.
            sample.ready = 0;
            if constexpr (!State::logged)
            {
                fs_jobs(state.fs).wait_writable(hold);
            }
            if (state.retry_reclaim && !(State::logged && op == cli::request_op::sync))
            {
                reclaim_unlinked(state);
            }
            if (stats)
            {
                sample.ready = monotonic_ns();
            }
        }
        state.fs.require_live();
        if constexpr (op == cli::request_op::read)
        {
            const bool point = range.length == 4_KiB;
            if (state.parallel_reads && range.offset >= 0 && (point || (State::logged && range.length >= 128_KiB))
                && (!state.queued_only || state.readers.load(std::memory_order_relaxed) > 1))
            {
                if (interrupted())
                {
                    reject(EINTR);
                    return;
                }
                std::optional<logged_session::image_read> image;
                if constexpr (State::logged)
                {
                    if (point)
                    {
                        image = state.fs.prepare_image(range.ino, range.offset);
                    }
                }
                auto hint = image ? nullptr : state.fs.prepare_read_hint(range.ino, range.offset, range.length);
                if (hint || (image && !image->resident()))
                {
                    // A native hint only warms the cache. Revalidate any
                    // inline page against its absolute position and LSN.
                    if (stats)
                    {
                        sample.ready = 0;
                        sample.unlocked = monotonic_ns();
                    }
                    hold.unlock();
                    cli::yield_receiver();
                    if (image)
                    {
                        image->fetch();
                    }
                    else
                    {
                        hint();
                        hint = {};
                    }
                    if (stats)
                    {
                        sample.hinted = monotonic_ns();
                        sample.again = fair ? 0 : sample.hinted;
                    }
                    hold = acquire(
                        [&]
                        {
                            if (stats)
                            {
                                sample.again = monotonic_ns();
                            }
                        }
                    );
                    if (!hold.owns_lock())
                    {
                        timer.stop();
                        reject(EINTR);
                        return;
                    }
                    if (stats)
                    {
                        sample.ready = monotonic_ns();
                    }
                    state.fs.require_live();
                    if (interrupted())
                    {
                        reject(EINTR);
                        return;
                    }
                }
                else if (image)
                {
                    // A resident fetch only checks the CRC of one held page.
                    image->fetch();
                }
                if constexpr (State::logged)
                {
                    if (auto bytes = image ? image->finish() : nullptr)
                    {
                        state.maintenance.request(hold, [&] { state.fs.touch_access(range.ino); });
                        timer.stop();
                        hold.unlock();
                        sample.reply = fuse_reply_buf(req, reinterpret_cast<const char*>(bytes->data()), bytes->size());
                        return;
                    }
                }
            }
        }
        // An interrupt can arrive while acquiring the maintenance guard
        // or waiting for enrollment. Never cancel after mutation begins.
        if (fair && interrupted())
        {
            reject(EINTR);
            return;
        }
        state.start_trace(entered);
        constexpr bool demand = op == cli::request_op::read || op == cli::request_op::write;
        std::conditional_t<State::logged && demand, logged_session::demand, std::nullptr_t> work{};
        const auto invoke = [&]
        {
            if constexpr (op >= cli::request_op::lookup)
            {
                fn(state);
            }
            else
            {
                std::optional<io::path_timing::capture> capture;
                if (profile)
                {
                    capture.emplace(sample.path);
                }
                if constexpr (demand)
                {
                    logged_session::demand* plan = nullptr;
                    if constexpr (State::logged)
                    {
                        if (state.parallel_reads && state.fs.writable())
                        {
                            plan = &work;
                        }
                    }
                    sample.reply = fn(state, reject, plan);
                }
                else
                {
                    sample.reply = fn(state, reject);
                }
            }
        };
        if constexpr (State::logged)
        {
            if constexpr (demand)
            {
                for (;;)
                {
                    try
                    {
                        state.maintenance.request(hold, invoke);
                        break;
                    }
                    catch (const logged_session::demand::miss&)
                    {
                        // No cache token, inode, write plan or handle survives.
                        const auto start = stats ? monotonic_ns() : 0;
                        hold.unlock();
                        cli::yield_receiver();
                        work.fetch();
                        const auto done = stats ? monotonic_ns() : 0;
                        auto turn = done;
                        hold = acquire(
                            [&]
                            {
                                if (stats)
                                {
                                    turn = monotonic_ns();
                                }
                            }
                        );
                        if (stats)
                        {
                            sample.fetch_ns += done - start;
                            sample.requeue_ns += turn - done;
                            sample.relock_ns += monotonic_ns() - turn;
                        }
                        if (!hold || interrupted())
                        {
                            reject(EINTR);
                            return;
                        }
                        state.fs.require_live();
                    }
                }
            }
            else
            {
                state.maintenance.request(hold, invoke);
            }
            if constexpr (op == cli::request_op::sync)
            {
                timer.stop();
                hold.unlock();
                sample.reply = fuse_reply_err(req, 0);
            }
            if constexpr (op == cli::request_op::write)
            {
                if (page->reply)
                {
                    timer.stop();
                    if (cli::combining && cli::pass_receiver && !fair && !stats && !state.trace)
                    {
                        cli::combining->guard = std::move(hold);
                        cli::combining->reply = req;
                        return;
                    }
                    hold.unlock();
                    sample.reply = fuse_reply_write(req, page->source.size());
                }
            }
        }
        else
        {
            invoke();
        }
    }
    catch (const error& e)
    {
        int code = EIO;
        // A failed mutation can report the original adapter error before
        // subsequent requests see the poison latch. Neither is a caller error.
        switch (state.array && state.array->poisoned() ? errc::io : e.code)
        {
            case errc::no_space:
                code = ENOSPC;
                break;
            case errc::invalid:
                code = EINVAL;
                break;
            case errc::resource:
                code = EBUSY;
                break;
            case errc::read_only:
                code = state.fs.writable() ? EIO : EROFS;
                break;
            case errc::unsupported:
                code = EOPNOTSUPP;
                break;
            default:
                break;
        }
        timer.stop();
        reject(code);
    }
    catch (const std::exception& e)
    {
        timer.stop();
        reject(EIO);
    }
    catch (...)
    {
        timer.stop();
        reject(EIO);
    }
}

fuse_entry_param entry(const auto& state, const shora_fs::file& f)
{
    fuse_entry_param e{};
    e.ino = f.ino;
    // shora_fs::add advances a checked counter. Slots can be recycled,
    // inode numbers cannot recur within this FUSE connection.
    e.generation = 1;
    e.attr = attributes(state.fs, f);
    e.entry_timeout = state.kernel_cache ? state.lifetime : 0;
    e.attr_timeout = state.attribute_timeout(f);
    return e;
}

void reply_attributes(auto& state, fuse_req_t req, fuse_ino_t ino)
{
    if (auto file = state.fs.stat(ino))
    {
        auto st = attributes(state.fs, *file);
        fuse_reply_attr(req, &st, state.attribute_timeout(*file));
        return;
    }
    fuse_reply_err(req, ENOENT);
}

// Free unlinked files without kernel references. The caller holds the
// maintenance guard. A failure, such as during native enrollment, keeps
// the file for the next modifying request or the next writable mount.
void reclaim_unlinked(auto& state) noexcept
{
    state.retry_reclaim = false;
    std::vector<std::uint64_t> ready;
    try
    {
        ready = state.refs.reclaimable();
    }
    catch (...)
    {
        state.retry_reclaim = true;
        return;
    }
    if (state.no_open && state.fs.format_version() == 3 && ready.size() > 1)
    {
        // One chain patch per run. Bound the number of trees retired
        // together, and fall back to individual edits on failure.
        std::ranges::sort(ready);
        while (ready.size() > 1)
        {
            const auto group = std::span(ready).last(std::min<std::size_t>(16, ready.size()));
            try
            {
                if constexpr (requires { state.fs.reclaim_batch(group); })
                {
                    state.fs.reclaim_batch(group);
                }
                else
                {
                    break;
                }
            }
            catch (...)
            {
                break;
            }
            for (const auto ino : group)
            {
                state.refs.reclaimed(ino);
            }
            ready.resize(ready.size() - group.size());
        }
    }
    for (const auto ino : ready)
    {
        try
        {
            const auto file = state.fs.stat(ino);
            if (file && file->parent == shora_fs::unlinked)
            {
                state.fs.reclaim(ino);
            }
            state.refs.reclaimed(ino);
        }
        catch (...)
        {
            state.retry_reclaim = true;
        }
    }
}

void forget(auto& state, std::span<const fuse_forget_data> items) noexcept
{
    try
    {
        bool reclaim = false;
        for (const auto& item : items)
        {
            if (state.refs.forget(item.ino, item.nlookup))
            {
                reclaim = true;
            }
        }
        if (reclaim)
        {
            const auto hold = state.maintenance.acquire();
            state.fs.require_live();
            reclaim_unlinked(state);
        }
    }
    catch (...)
    {
        state.retry_reclaim = true;
    }
}

void release(auto& state, fuse_ino_t ino)
{
    if (state.no_open)
    {
        return;
    }
    state.window.invalidate(ino);
    if (state.refs.close(ino))
    {
        reclaim_unlinked(state);
    }
}

// The lookup reference must exist before the kernel can send FORGET.
template <class Reply>
int reply_entry(auto& state, const shora_fs::file& file, Reply reply)
{
    const auto e = entry(state, file);
    const bool counted = !file.directory && state.fs.writable();
    if (counted)
    {
        state.refs.add_lookup(file.ino);
    }
    const int rc = reply(e);
    if (rc < 0 && counted && state.refs.forget(file.ino, 1))
    {
        reclaim_unlinked(state);
    }
    return rc;
}

fs_control control(auto& fs, fuse_ino_t ino, const fs_control& in)
{
    using op = fs_control::operation;
    using action = shora_fs::selection;
    auto file = fs.stat(ino);
    require(in.version == fs_control{}.version && file && !file->directory, errc::invalid, "invalid control request");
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
    fs_log_stats log;
    if constexpr (requires { fs.log_stats(); })
    {
        log = fs.log_stats();
    }
    return {
        in.version,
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
        s.reclaimed,
        s.used,
        s.kept_history,
        s.reclaimable_history,
        log
    };
}

std::uint64_t number(std::string_view arg)
{
    std::uint64_t n = 0;
    auto [ptr, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), n);
    require(ec == std::errc{} && ptr == arg.data() + arg.size(), errc::invalid, "expected unsigned decimal bytes");
    return n;
}

void report_fragments(std::ostream& out, const fragment_stats& f)
{
    out << R"(,"fragment_started":)" << f.started << R"(,"fragment_metadata_pages":)" << f.metadata_pages
        << R"(,"fragment_metadata_splits":)" << f.metadata_splits << R"(,"fragment_address_splits":)"
        << f.address_splits << R"(,"fragment_budget_splits":)" << f.budget_splits;
    static constexpr std::array
        names{"filled", "clean", "cancelled", "changed", "metadata", "addresses", "budget", "inflight", "error"};
    static_assert(names.size() == fragment_stats::count);
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        out << R"(,"fragment_)" << names[i] << R"(":)" << f.outcomes[i];
    }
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
    const bool tier = !gc && std::string_view(argv[2]) == "tier";
    fs_control msg;
    if (tier)
    {
        require(argc == 4, errc::invalid, "usage: shorafs cache tier FILE");
    }
    else if (gc)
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
        require(actions.contains(argv[2]), errc::invalid, "expected pin, unpin, prefetch, drop, stats or tier");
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
    fs_tier_stats snapshot;
    int rc = tier ? ::ioctl(fd, fs_tier_ioctl, &snapshot) : ::ioctl(fd, fs_ioctl, &msg);
    int code = errno;
    fs_image_stats images;
    fragment_stats fragments;
    const bool have_images = rc == 0 && !tier && msg.log.capacity && ::ioctl(fd, fs_image_ioctl, &images) == 0;
    const bool have_fragments = rc == 0 && !tier && msg.log.capacity && ::ioctl(fd, fs_fragment_ioctl, &fragments) == 0;
    ::close(fd);
    if (rc < 0)
    {
        throw std::system_error(
            code,
            std::generic_category(),
            tier ? "shoraFS tier statistics ioctl" : "shoraFS ioctl"
        );
    }
    if (tier)
    {
        require(
            rc == 0 && snapshot.version == 1 && snapshot.enabled <= 1,
            errc::unsupported,
            "incompatible shoraFS tier statistics reply"
        );
        std::cout << R"({"enabled":)" << (snapshot.enabled ? "true" : "false") << R"(,"slots":)" << snapshot.slots
                  << R"(,"hits":)" << snapshot.hits << R"(,"misses":)" << snapshot.misses << R"(,"writes":)"
                  << snapshot.writes << R"(,"errors":)" << snapshot.errors << R"(,"corrupt":)" << snapshot.corrupt
                  << R"(,"eligible":)" << snapshot.eligible << R"(,"eligible_hits":)" << snapshot.eligible_hits
                  << "}\n";
        return 0;
    }
    std::cout << R"({"capacity":)" << msg.capacity << R"(,"resident":)" << msg.resident << R"(,"pinned":)" << msg.pinned
              << R"(,"hits":)" << msg.hits << R"(,"misses":)" << msg.misses << R"(,"promotions":)" << msg.promotions
              << R"(,"volume":)" << msg.volume << R"(,"live":)" << msg.live << R"(,"written":)" << msg.written
              << R"(,"reserve":)" << msg.reserve << R"(,"resets":)" << msg.resets << R"(,"relocated":)" << msg.relocated
              << R"(,"reclaimed":)" << msg.reclaimed << R"(,"used":)" << msg.used << R"(,"kept_history":)"
              << msg.kept_history << R"(,"reclaimable_history":)" << msg.reclaimable_history;
    cli::report_log(std::cout, msg.log);
    if (have_images)
    {
        cli::report_images(std::cout, images);
    }
    if (have_fragments)
    {
        report_fragments(std::cout, fragments);
    }
    std::cout << "}\n";
    return 0;
}

template <class State>
void callbacks<State>::create_file(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, fuse_file_info* fi)
{
    request<cli::request_op::create>(
        req,
        [&](State& state)
        {
            if (std::strlen(name) > shora_fs::max_name)
            {
                return fuse_reply_err(req, ENAMETOOLONG);
            }
            if (state.fs.lookup(name, parent))
            {
                return fuse_reply_err(req, EEXIST);
            }
            auto attrs = creation_attributes(state.fs, *fuse_req_ctx(req), parent, mode, false);
            state.changing(parent);
            const auto file = state.fs.create(name, parent, attrs);
            if (!fi)
            {
                return reply_entry(state, file, [&](const auto& e) { return fuse_reply_entry(req, &e); });
            }
            state.open_file(file.ino, fi);
            const int rc = reply_entry(state, file, [&](const auto& e) { return fuse_reply_create(req, &e, fi); });
            if (rc < 0)
            {
                release(state, file.ino);
            }
            return rc;
        },
        true
    );
}

// A directory view can outlive the name or even its inode. Keep its
// original dirent and cookie, but a zero nodeid tells Linux to skip dcache
// population and the lookup reference for a stale name or a dot entry.
fuse_entry_param directory_entry(const auto& state, fuse_ino_t parent, const shora_fs::directory_entry& file)
{
    if (file.name != "." && file.name != "..")
    {
        auto live = state.fs.stat(file.ino);
        if (live && live->parent == parent && live->name == file.name)
        {
            return entry(state, *live);
        }
    }
    fuse_entry_param e{};
    e.attr.st_ino = file.ino;
    e.attr.st_mode = file.directory ? S_IFDIR : S_IFREG;
    return e;
}

template <class State>
template <bool plus>
void callbacks<State>::read_directory(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, fuse_file_info* fi)
{
    request(
        req,
        [&](State& state)
        {
            if (off < 0)
            {
                return fuse_reply_err(req, EINVAL);
            }
            if (!off && state.cached_directories())
            {
                // At zero a kernel hit starts a pass without calling us.
                // On a miss, refresh both the saved names and the parent.
                state.fs.open_directory(ino, fi->fh);
                state.directories.start(ino, fi->fh);
            }
            // With no OPENDIR there is no RELEASEDIR either. Keep at most
            // one immutable view (or bounded cursor) under the guard. A
            // different stream can resume from its ordinal cookie alone.
            if (state.no_opendir && state.shared_directory != ino)
            {
                if (state.shared_directory)
                {
                    state.fs.close_directory(state.shared_directory, 0);
                    state.shared_directory = 0;
                }
                state.fs.open_directory(ino, 0);
                state.shared_directory = ino;
            }
            std::vector<char> buf;
            std::size_t used = 0;
            std::vector<shora_fs::directory_entry> files;
            std::vector<fuse_ino_t> lookups;
            bool full = false;
            while (!full && used < size)
            {
                state.fs.read_directory(ino, fi->fh, off, files);
                if (files.empty())
                {
                    break;
                }
                // An EOF probe needs no reply storage.
                buf.resize(size);
                for (const auto& file : files)
                {
                    auto* out = buf.data() + used;
                    const auto left = size - used;
                    std::size_t n = 0;
                    if constexpr (plus)
                    {
                        const auto e = directory_entry(state, ino, file);
                        n = fuse_add_direntry_plus(req, out, left, file.name.c_str(), &e, off + 1);
                        if (n <= left && e.ino && !file.directory && state.fs.writable())
                        {
                            lookups.push_back(e.ino);
                        }
                    }
                    else
                    {
                        struct stat st{};
                        st.st_ino = file.ino;
                        st.st_mode = file.directory ? S_IFDIR : S_IFREG;
                        n = fuse_add_direntry(req, out, left, file.name.c_str(), &st, off + 1);
                    }
                    if (n > left)
                    {
                        full = true;
                        break;
                    }
                    ++off;
                    used += n;
                }
            }
            if (used)
            {
                state.fs.touch_access(ino);
            }
            // As for reply_entry, install counts before sending. Only live
            // names can have acquired a count, so rollback cannot reclaim.
            std::size_t counted = 0;
            try
            {
                for (const auto child : lookups)
                {
                    state.refs.add_lookup(child);
                    ++counted;
                }
            }
            catch (...)
            {
                for (const auto child : std::span(lookups).first(counted))
                {
                    state.refs.forget(child, 1);
                }
                throw;
            }
            const auto rc = fuse_reply_buf(req, buf.data(), used);
            if (rc < 0)
            {
                for (const auto child : lookups)
                {
                    state.refs.forget(child, 1);
                }
            }
            return rc;
        }
    );
}

template <class State>
fuse_lowlevel_ops callbacks<State>::operations(bool plus)
{
    using mount_state = State;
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
        if (cmd == fs_history_ioctl)
        {
            if (fuse_req_ctx(req)->uid != 0)
            {
                fuse_reply_err(req, EPERM);
                return;
            }
            if (ino != shora_fs::root || (flags & FUSE_IOCTL_UNRESTRICTED) || size != sizeof(fs_history_control)
                || out != size)
            {
                fuse_reply_err(req, EINVAL);
                return;
            }
            fs_history_control input;
            std::memcpy(&input, data, size);
            request(
                req,
                [&](mount_state& state)
                {
                    try
                    {
                        if constexpr (State::logged)
                        {
                            return fuse_reply_err(req, EOPNOTSUPP);
                        }
                        else
                        {
                            state.history.execute(state.fs, state.admin, input);
                        }
                    }
                    catch (const error& e)
                    {
                        if (e.code == errc::unavailable)
                        {
                            return fuse_reply_err(req, ESTALE);
                        }
                        throw;
                    }
                    return fuse_reply_ioctl(req, 0, &input, sizeof(input));
                },
                cli::changes_history(input.action)
            );
            return;
        }
        request(
            req,
            [&](mount_state& state)
            {
                if constexpr (State::logged)
                {
                    if ((cmd == fs_image_ioctl || cmd == fs_fragment_ioctl) && !(flags & FUSE_IOCTL_UNRESTRICTED))
                    {
                        const auto file = state.fs.stat(ino);
                        if (size || out != _IOC_SIZE(cmd) || !file || file->directory)
                        {
                            return fuse_reply_err(req, EINVAL);
                        }
                        if (cmd == fs_fragment_ioctl)
                        {
                            const auto counters = state.fs.read_stats().fragments;
                            return fuse_reply_ioctl(req, 0, &counters, sizeof(counters));
                        }
                        const auto images = state.fs.image_stats();
                        return fuse_reply_ioctl(req, 0, &images, sizeof(images));
                    }
                }
                if ((flags & FUSE_IOCTL_UNRESTRICTED) || (cmd != fs_ioctl && cmd != fs_tier_ioctl))
                {
                    return fuse_reply_err(req, ENOTTY);
                }
                if (cmd == fs_tier_ioctl)
                {
                    const auto file = state.fs.stat(ino);
                    if (size || out != sizeof(fs_tier_stats) || !file || file->directory)
                    {
                        return fuse_reply_err(req, EINVAL);
                    }
                    const auto t = state.fs.tier_stats();
                    const fs_tier_stats result{
                        1,
                        t.enabled,
                        t.slots,
                        t.hits,
                        t.misses,
                        t.writes,
                        t.errors,
                        t.corrupt,
                        t.eligible,
                        t.eligible_hits
                    };
                    return fuse_reply_ioctl(req, 0, &result, sizeof(result));
                }
                if (size != sizeof(fs_control) || out != sizeof(fs_control))
                {
                    return fuse_reply_err(req, EINVAL);
                }
                fs_control input;
                std::memcpy(&input, data, sizeof(input));
                if (input.action == fs_control::operation::drop)
                {
                    state.window.invalidate(ino);
                }
                auto result = control(state.fs, ino, input);
                return fuse_reply_ioctl(req, 0, &result, sizeof(result));
            },
            cmd == fs_ioctl
        );
    };
    ops.lookup = [](fuse_req_t req, fuse_ino_t parent, const char* name)
    {
        request<cli::request_op::lookup>(
            req,
            [&](mount_state& state)
            {
                if (std::strlen(name) > shora_fs::max_name)
                {
                    return fuse_reply_err(req, ENAMETOOLONG);
                }
                auto file = state.fs.lookup(name, parent);
                if (!file)
                {
                    if (state.kernel_cache)
                    {
                        fuse_entry_param missing{};
                        missing.entry_timeout = mount_state::lifetime;
                        return fuse_reply_entry(req, &missing);
                    }
                    return fuse_reply_err(req, ENOENT);
                }
                return reply_entry(state, *file, [&](const auto& e) { return fuse_reply_entry(req, &e); });
            }
        );
    };
    ops.getattr = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info*)
    { request<cli::request_op::getattr>(req, [&](mount_state& state) { reply_attributes(state, req, ino); }); };
    ops.setattr = [](fuse_req_t req, fuse_ino_t ino, struct stat* st, int flags, fuse_file_info*)
    {
        request<cli::request_op::setattr>(
            req,
            [&](mount_state& state)
            {
                auto current = state.fs.stat(ino);
                if (!current)
                {
                    fuse_reply_err(req, ENOENT);
                    return;
                }
                const bool resize = flags & FUSE_SET_ATTR_SIZE;
                const bool persistent = state.fs.format_version() >= 3;
                if (!persistent && (!resize || (flags & (FUSE_SET_ATTR_MODE | FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID))))
                {
                    fuse_reply_err(req, EOPNOTSUPP);
                    return;
                }
                if (resize && (current->directory || st->st_size < 0))
                {
                    fuse_reply_err(req, current->directory ? EISDIR : EINVAL);
                    return;
                }
                if (resize)
                {
                    state.window.invalidate(ino);
                }
                if (persistent)
                {
                    state.fs.set_attributes(ino, changed_attributes(*current, *st, flags));
                }
                else
                {
                    state.fs.truncate(ino, st->st_size);
                }
                reply_attributes(state, req, ino);
            },
            true
        );
    };
    ops.mkdir = [](fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (std::strlen(name) > shora_fs::max_name)
                {
                    return fuse_reply_err(req, ENAMETOOLONG);
                }
                if (state.fs.lookup(name, parent))
                {
                    return fuse_reply_err(req, EEXIST);
                }
                auto attrs = creation_attributes(state.fs, *fuse_req_ctx(req), parent, mode, true);
                state.changing(parent);
                auto e = entry(state, state.fs.mkdir(name, parent, attrs));
                return fuse_reply_entry(req, &e);
            },
            true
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
                if (!state.fs.directory_empty(f->ino))
                {
                    return fuse_reply_err(req, ENOTEMPTY);
                }
                state.changing(parent);
                state.fs.rmdir(name, parent);
                state.directories.removed(f->ino);
                return fuse_reply_err(req, 0);
            },
            true
        );
    };
    ops.opendir = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (state.no_opendir)
                {
                    return fuse_reply_err(req, ENOSYS);
                }
                auto self = state.fs.stat(ino);
                if (!self)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                if (!self->directory)
                {
                    return fuse_reply_err(req, ENOTDIR);
                }
                fi->fh = ++state.handle;
                state.fs.open_directory(ino, fi->fh);
                fi->cache_readdir = state.kernel_cache && !state.fs.writable();
                fi->keep_cache = fi->cache_readdir;
                if (state.cached_directories())
                {
                    // Opening a second stream without KEEP_CACHE would
                    // evict the owner's pages. Leave handles opened on an
                    // empty directory for setup and fsync out of contention.
                    fi->keep_cache = true;
                    try
                    {
                        if (!state.fs.directory_empty(ino))
                        {
                            state.directories.claim(ino, *fi);
                        }
                    }
                    catch (...)
                    {
                        state.fs.close_directory(ino, fi->fh);
                        throw;
                    }
                }
                int rc = fuse_reply_open(req, fi);
                if (rc < 0)
                {
                    state.directories.release(ino, fi->fh);
                    state.fs.close_directory(ino, fi->fh);
                }
                return rc;
            }
        );
    };
    ops.releasedir = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi)
    {
        request(
            req,
            [&](mount_state& state)
            {
                state.directories.release(ino, fi->fh);
                state.fs.close_directory(ino, fi->fh);
                fuse_reply_err(req, 0);
            },
            false,
            interruption::finish_close
        );
    };
    ops.readdir = read_directory<false>;
    if (plus)
    {
        ops.readdirplus = read_directory<true>;
    }
    ops.create = create_file;
    ops.mknod = [](fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, dev_t)
    {
        if (!S_ISREG(mode) && (mode & S_IFMT))
        {
            fuse_reply_err(req, EOPNOTSUPP);
            return;
        }
        create_file(req, parent, name, mode, nullptr);
    };
    ops.open = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi)
    {
        request<cli::request_op::open>(
            req,
            [&](mount_state& state)
            {
                if (state.no_open)
                {
                    return fuse_reply_err(req, ENOSYS);
                }
                auto file = state.fs.stat(ino);
                if (!file)
                {
                    // The name was removed or replaced after LOOKUP. This
                    // makes the kernel resolve the path once more.
                    return fuse_reply_err(req, ESTALE);
                }
                if (file->directory)
                {
                    return fuse_reply_err(req, EISDIR);
                }
                if (state.parallel_direct && !state.refs.compatible(ino, fi->flags & O_DIRECT))
                {
                    return fuse_reply_err(req, EBUSY);
                }
                if (fi->flags & O_TRUNC)
                {
                    state.window.invalidate(ino);
                    state.fs.truncate_zero(ino);
                }
                state.open_file(ino, fi);
                int rc = 0;
#if FUSE_VERSION < 315
                if (state.parallel_direct && fi->direct_io)
                {
                    // libfuse before 3.15 has no field for bit 6. OPEN
                    // has a fixed Linux wire reply. CREATE stays serial
                    // until reopen on these older libraries.
                    constexpr unsigned parallel = 1U << 6;
                    const fuse_open_out out{fi->fh, FOPEN_DIRECT_IO | parallel, 0};
                    rc = fuse_reply_buf(req, reinterpret_cast<const char*>(&out), sizeof(out));
                }
                else
#endif
                {
                    rc = fuse_reply_open(req, fi);
                }
                if (rc < 0)
                {
                    release(state, ino);
                }
                return rc;
            },
            (fi->flags & O_TRUNC) != 0
        );
    };
    ops.release = [](fuse_req_t req, fuse_ino_t ino, fuse_file_info*)
    {
        request<cli::request_op::release>(
            req,
            [&](mount_state& state)
            {
                fuse_reply_err(req, 0);
                release(state, ino);
            },
            false,
            interruption::finish_close
        );
    };
    ops.read = [](fuse_req_t req, fuse_ino_t ino, size_t n, off_t off, fuse_file_info* fi)
    {
        if (n != 4_KiB)
        {
            cli::yield_receiver();
        }
        // Count callbacks waiting for admission too. An isolated request
        // on the automatic path need not walk the tree twice.
        auto& mount = *static_cast<mount_state*>(fuse_req_userdata(req));
        bool counted = mount.queued_only && n == 4_KiB;
        if (counted)
        {
            mount.readers.fetch_add(1, std::memory_order_relaxed);
        }
        // A depth-one issuer may submit its next read as soon as the
        // reply reaches the pipe, before this callback returns.
        const auto done = [&]
        {
            if (std::exchange(counted, false))
            {
                mount.readers.fetch_sub(1, std::memory_order_relaxed);
            }
        };
        request<cli::request_op::read>(
            req,
            [&](mount_state& state, auto reject, [[maybe_unused]] logged_session::demand* work)
            {
                if (off < 0)
                {
                    return reject(EINVAL);
                }
                if constexpr (mount_state::logged)
                {
                    // Only an independently pinned log image can bypass
                    // submission. Do not yield inside a mutable read window
                    // or refill it after the writer's invalidation.
                    state.fs.wait_for_submission();
                }
                int result = 0;
                state.window.read(
                    ino,
                    fi->fh,
                    off,
                    n,
                    [&](std::size_t length)
                    {
                        if constexpr (mount_state::logged)
                        {
                            return state.fs.read(ino, off, length, work);
                        }
                        return state.fs.read(ino, off, length);
                    },
                    [&](std::span<const std::uint8_t> bytes)
                    {
                        state.fs.touch_access(ino);
                        done();
                        result = fuse_reply_buf(req, reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    }
                );
                return result;
            },
            false,
            interruption::allowed,
            {ino, off, n}
        );
        done(); // Includes failures and interrupted admission.
    };
    ops.write = [](fuse_req_t req, fuse_ino_t ino, const char* buf, size_t n, off_t off, fuse_file_info* fi)
    {
        if (n > 4_KiB || fi->writepage || (fi->fh & mount_state::synchronous) || (fi->flags & (O_SYNC | O_DSYNC)))
        {
            cli::yield_receiver();
        }
        page_write page{{reinterpret_cast<const std::uint8_t*>(buf), n}, ino, off};
        request<cli::request_op::write>(
            req,
            [&](mount_state& state, auto reject, [[maybe_unused]] logged_session::demand* work)
            {
                if (off < 0)
                {
                    return reject(EINVAL);
                }
                // In cached mode generic_write_checks already chose the
                // position under the inode lock. Moving it here would split
                // the kernel page and the daemon's copy (including mmap).
                if (!state.kernel_cache && (fi->flags & O_APPEND))
                {
                    auto f = state.fs.stat(ino);
                    if (!f)
                    {
                        return reject(ENOENT);
                    }
                    off = static_cast<off_t>(f->size);
                }
                // Only an overflowing file range is EFBIG. Device, arena
                // and journal bounds failures are internal I/O errors.
                if (std::cmp_greater(n, INT64_MAX - off))
                {
                    return reject(EFBIG);
                }
                cli::attribute_replies::batch pending;
                if (state.replies && fi->writepage)
                {
                    pending.push_back({req, ino, n});
                }
                state.window.invalidate(ino);
                const std::span bytes{reinterpret_cast<const std::uint8_t*>(buf), n};
                if constexpr (mount_state::logged)
                {
                    const bool buffered = state.kernel_cache && !(fi->flags & (O_DIRECT | O_SYNC | O_DSYNC))
                                          && !(fi->fh & mount_state::synchronous);
                    const auto* image = off % 4_KiB == 0 ? page.prepared : nullptr;
                    if (image)
                    {
                        state.fs.write(ino, off, *image->bytes, buffered, image);
                    }
                    else
                    {
                        state.fs.write(ino, off, bytes, buffered, nullptr, work);
                    }
                }
                else
                {
                    state.fs.write(ino, off, bytes);
                }
                // Direct and write-through requests include file flags.
                // Mapped writeback can omit them.
                if ((fi->fh & mount_state::synchronous) || (fi->flags & (O_SYNC | O_DSYNC))
                    || (state.no_open && !fi->fh && fi->writepage))
                {
                    state.fs.sync();
                }
                state.finish(req, 'W');
                if (mount_state::logged && pending.empty())
                {
                    page.reply = true;
                    return 0;
                }
                return pending.empty() ? fuse_reply_write(req, n) : state.replies->submit(pending);
            },
            true,
            interruption::allowed,
            {},
            &page
        );
    };
    ops.lseek = [](fuse_req_t req, fuse_ino_t ino, off_t off, int whence, fuse_file_info*)
    {
        request(
            req,
            [&](mount_state& state)
            {
                if (whence != SEEK_DATA && whence != SEEK_HOLE)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                using target = shora_fs::seek_target;
                const auto pos = state.fs.seek(ino, off, whence == SEEK_DATA ? target::data : target::hole);
                return pos ? fuse_reply_lseek(req, static_cast<off_t>(*pos)) : fuse_reply_err(req, ENXIO);
            }
        );
    };
    ops.fallocate = [](fuse_req_t req, fuse_ino_t ino, int mode, off_t offset, off_t length, fuse_file_info* fi)
    {
        cli::yield_receiver();
        request(
            req,
            [&](mount_state& state)
            {
                if (offset < 0 || length <= 0)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                if (length > INT64_MAX - offset)
                {
                    return fuse_reply_err(req, EFBIG);
                }
                state.window.invalidate(ino);
                switch (mode)
                {
                    case FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE:
                        state.fs.punch_hole(ino, offset, length);
                        break;
                    case FALLOC_FL_ZERO_RANGE:
                    case FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE:
                        state.fs.zero_range(ino, offset, length, mode & FALLOC_FL_KEEP_SIZE);
                        break;
                    default:
                        // A CoW write needs fresh append space. Writing zeros
                        // here cannot guarantee a subsequent allocation.
                        return fuse_reply_err(req, EOPNOTSUPP);
                }
                if ((fi->fh & mount_state::synchronous) || (state.no_open && !fi->fh))
                {
                    state.fs.sync();
                }
                return fuse_reply_err(req, 0);
            },
            true
        );
    };
    ops.copy_file_range = [](fuse_req_t req,
                             fuse_ino_t source,
                             off_t from,
                             fuse_file_info*,
                             fuse_ino_t dest,
                             off_t to,
                             fuse_file_info* out,
                             size_t length,
                             int flags)
    {
        cli::yield_receiver();
        request(
            req,
            [&](mount_state& state)
            {
                if (from < 0 || to < 0 || flags)
                {
                    return fuse_reply_err(req, EINVAL);
                }
                // Linux falls back to writes carrying the destination
                // flags. ENOSYS would disable future copies to CREATE
                // handles, where the synchronous bit is known.
                if (state.no_open && !out->fh && state.fs.writable())
                {
                    return fuse_reply_err(req, EOPNOTSUPP);
                }
                const auto room = static_cast<std::uint64_t>(INT64_MAX - to);
                if (length > room)
                {
                    // COPY_FILE_RANGE clips to the source EOF first.
                    const auto file = state.fs.stat(source);
                    if (file && file->size > static_cast<std::uint64_t>(from) + room)
                    {
                        return fuse_reply_err(req, EFBIG);
                    }
                }
                cli::attribute_replies::batch pending;
                if (state.replies && state.fs.format_version() >= 3)
                {
                    pending.push_back({req, source, 0});
                }
                state.window.invalidate(dest);
                const auto copied = state.fs.copy_range(source, from, dest, to, length);
                if (copied)
                {
                    state.fs.touch_access(source);
                    if (out->fh & mount_state::synchronous)
                    {
                        state.fs.sync();
                    }
                    if (!pending.empty())
                    {
                        pending.front().count = copied;
                        return state.replies->submit(pending);
                    }
                }
                return fuse_reply_write(req, copied);
            },
            true
        );
    };
    ops.rename =
        [](fuse_req_t req, fuse_ino_t parent, const char* from, fuse_ino_t other, const char* to, unsigned flags)
    {
        request<cli::request_op::rename>(
            req,
            [&](mount_state& state)
            {
                if (std::strlen(from) > shora_fs::max_name || std::strlen(to) > shora_fs::max_name)
                {
                    return fuse_reply_err(req, ENAMETOOLONG);
                }
                if ((flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT))
                    || ((flags & RENAME_EXCHANGE) && flags != RENAME_EXCHANGE))
                {
                    return fuse_reply_err(req, EINVAL);
                }
                if (flags & RENAME_WHITEOUT)
                {
                    return fuse_reply_err(req, EOPNOTSUPP);
                }
                auto source = state.fs.lookup(from, parent);
                if (!source)
                {
                    return fuse_reply_err(req, ENOENT);
                }
                bool keep = false;
                auto victim = state.fs.lookup(to, other);
                const auto changing = [&]
                {
                    state.changing(parent);
                    if (parent != other)
                    {
                        state.changing(other);
                        // The moved directory's own ".." changes too.
                        if (source->directory)
                        {
                            state.changing(source->ino);
                        }
                        if (flags == RENAME_EXCHANGE && victim->directory)
                        {
                            state.changing(victim->ino);
                        }
                    }
                };
                if (flags == RENAME_EXCHANGE)
                {
                    if (!victim)
                    {
                        return fuse_reply_err(req, ENOENT);
                    }
                    changing();
                    state.fs.exchange(source->ino, victim->ino);
                    return fuse_reply_err(req, 0);
                }
                if (victim && flags == RENAME_NOREPLACE)
                {
                    return fuse_reply_err(req, EEXIST);
                }
                if (victim && victim->ino != source->ino)
                {
                    if (victim->directory != source->directory)
                    {
                        return fuse_reply_err(req, victim->directory ? EISDIR : ENOTDIR);
                    }
                    if (victim->directory && !state.fs.directory_empty(victim->ino))
                    {
                        return fuse_reply_err(req, ENOTEMPTY);
                    }
                    // An open can already have resolved the old name. Keep
                    // the file for its lookup references as well.
                    keep = !victim->directory && state.refs.referenced(victim->ino);
                    if (keep && state.fs.format_version() < 3)
                    {
                        if (state.refs.opened(victim->ino))
                        {
                            return fuse_reply_err(req, EBUSY);
                        }
                        keep = false;
                    }
                }
                changing();
                state.fs.rename(from, to, parent, other, keep);
                if (victim && victim->directory && victim->ino != source->ino)
                {
                    state.directories.removed(victim->ino);
                }
                if (keep)
                {
                    state.refs.add_unlinked(victim->ino);
                    reclaim_unlinked(state);
                }
                return fuse_reply_err(req, 0);
            },
            true
        );
    };
    ops.unlink = [](fuse_req_t req, fuse_ino_t parent, const char* name)
    {
        request<cli::request_op::unlink>(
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
                const bool keep = state.no_open ? state.refs.referenced(file->ino) : state.refs.opened(file->ino);
                if (keep && state.fs.format_version() < 3)
                {
                    return fuse_reply_err(req, EBUSY);
                }
                state.changing(parent);
                state.fs.unlink(name, parent, keep);
                if (keep)
                {
                    state.refs.add_unlinked(file->ino);
                    // FORGET can drop the final lookup without the guard
                    // between the keep decision and orphan registration.
                    if (state.no_open && !state.refs.referenced(file->ino))
                    {
                        reclaim_unlinked(state);
                    }
                }
                return fuse_reply_err(req, 0);
            },
            true
        );
    };
    // The on-disk inode stores one name. EPERM is the documented error of
    // link() on a filesystem without hard links, so callers can copy.
    ops.link = [](fuse_req_t req, fuse_ino_t, fuse_ino_t, const char*) { fuse_reply_err(req, EPERM); };
    ops.symlink = [](fuse_req_t req, const char*, fuse_ino_t, const char*) { fuse_reply_err(req, EPERM); };
    ops.readlink = [](fuse_req_t req, fuse_ino_t) { fuse_reply_err(req, EINVAL); };
    ops.forget = [](fuse_req_t req, fuse_ino_t ino, std::uint64_t lookups)
    {
        auto& state = *static_cast<mount_state*>(fuse_req_userdata(req));
        fuse_reply_none(req);
        forget(state, std::array{fuse_forget_data{ino, lookups}});
    };
    ops.forget_multi = [](fuse_req_t req, size_t count, fuse_forget_data* items)
    {
        auto& state = *static_cast<mount_state*>(fuse_req_userdata(req));
        if (state.no_open)
        {
            forget(state, {items, count});
        }
        else
        {
            for (const auto& item : std::span(items, count))
            {
                forget(state, {&item, 1});
            }
        }
        fuse_reply_none(req);
    };
    ops.fsync = [](fuse_req_t req, fuse_ino_t, int, fuse_file_info*)
    {
        request<cli::request_op::sync>(
            req,
            [&](mount_state& state, auto)
            {
                // A read-only session has no writes of its own. The request
                // guard still checks liveness for both files and directories.
                if (state.fs.writable())
                {
                    state.fs.sync();
                }
                state.finish(req, 'S');
                return mount_state::logged ? 0 : fuse_reply_err(req, 0);
            },
            true
        );
    };
    ops.fsyncdir = ops.fsync;
    ops.statfs = [](fuse_req_t req, fuse_ino_t)
    {
        request<cli::request_op::statfs>(
            req,
            [&](mount_state& state)
            {
                const auto usage = state.fs.stats();
                // Allocation is copy-on-write. Dead extents are reclaimable
                // and the GC reserve is not immediately available to users.
                const auto free = usage.capacity - std::min(usage.capacity, usage.used);
                struct statvfs stats{};
                stats.f_bsize = stats.f_frsize = 4096;
                stats.f_blocks = usage.capacity / stats.f_frsize;
                stats.f_bfree = free / stats.f_frsize;
                stats.f_bavail = (free - std::min(free, usage.reserve)) / stats.f_frsize;
                stats.f_files = usage.files;
                stats.f_ffree = stats.f_favail = usage.free_files;
                stats.f_namemax = shora_fs::max_name;
                return fuse_reply_statfs(req, &stats);
            }
        );
    };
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

struct frontend_options
{
    cli::band_close_policy band_close;
    bool kernel_cache = false;
    bool no_open = false;
    bool fuse_debug = false;
    bool trace = false;
    bool parallel_reads = false;
    bool queued_only = false;
    bool retain_read_hints = false;
    bool bounded = false;
    bool nearby_mirror_reads = false;
    bool join_raid6_reads = false;
    unsigned workers = 1;
    unsigned receivers = 0;
    unsigned uring_depth = 0;
    bool clone_fd = false;
    bool classic_loop = false;
    bool parallel_direct = false;
    std::unique_ptr<cli::fair_requests> fair;
    std::unique_ptr<cli::request_stats> stats;
    std::unique_ptr<cli::member_stats> members;
    std::size_t read_ahead = 0;
    std::string admin;
};

void report_reads(const stripe_read_stats& reads)
{
    std::cerr << R"(,"stripe_member_reads":)" << reads.member_reads << R"(,"stripe_cache_hits":)" << reads.cache_hits
              << R"(,"stripe_member_read_bytes":)" << reads.member_read_bytes << R"(,"scan_refills":)"
              << reads.scan_refills << R"(,"overlapping_refills":)" << reads.overlapping_refills
              << R"(,"guarded_reads":)" << reads.guarded_reads << R"(,"fragment_windows":)" << reads.fragment_windows
              << R"(,"fragment_peak_bytes":)" << reads.fragment_peak_bytes;
}

void begin_report(const frontend_options& frontend, const array_options& options)
{
    std::ostringstream out;
    out << R"({"workers":)" << frontend.workers << R"(,"stripe_cache_bytes":)" << options.stripe_cache_bytes
        << R"(,"read_inflight_bytes":)" << options.read_inflight_bytes << R"(,"readahead_window":)"
        << options.readahead_window;
    frontend.band_close.append(out);
    if (frontend.kernel_cache)
    {
        out << R"(,"kernel_cache":1)";
    }
    if (frontend.uring_depth)
    {
        out << R"(,"fuse_uring_depth":)" << frontend.uring_depth;
    }
    if (frontend.parallel_reads)
    {
        out << R"(,"parallel_reads":1)";
    }
    if (frontend.bounded)
    {
        out << R"(,"bounded":1)";
    }
    if (frontend.retain_read_hints)
    {
        out << R"(,"retain_read_hints":1)";
    }
    if (frontend.nearby_mirror_reads)
    {
        out << R"(,"nearby_mirror_reads":1)";
    }
    if (frontend.join_raid6_reads)
    {
        out << R"(,"join_raid6_reads":1)";
    }
    if (frontend.fair)
    {
        if (const auto grace = frontend.fair->grace(); grace.count())
        {
            out << R"(,"adaptive_requests":1,"request_grace_ms":)" << grace.count() << R"(,"request_grace_passes":)"
                << frontend.fair->passes();
        }
        else
        {
            out << R"(,"fair_requests":1)";
        }
        out << R"(,"request_queue_peak":)" << frontend.fair->peak();
    }
    if (frontend.stats)
    {
        frontend.stats->append(out, frontend.uring_depth != 0);
    }
    if (frontend.members)
    {
        out << R"(,"member_io":)" << frontend.members->json();
    }
    std::cerr << out.str();
}

template <class Fs>
fs_read_ahead::statistics serve(
    Fs& fs,
    stripe_array* array,
    const std::string& volume,
    const char* directory,
    const frontend_options& options,
    bool physical
)
{
    using mount_state = session_state<Fs>;
    mount_state state{
        .fs = fs,
        .maintenance = typename mount_state::owner(fs),
        .array = array,
        .window = fs_read_ahead(options.read_ahead)
    };
    state.trace = options.trace;
    state.fair = options.fair.get();
    state.stats = options.stats.get();
    state.parallel_reads = options.parallel_reads;
    state.queued_only = options.queued_only;
    std::optional<cli::fs_admin> service;
    if constexpr (!mount_state::logged)
    {
        service.emplace(
            fs,
            state.maintenance,
            *array,
            volume,
            physical,
            options.admin,
            directory,
            state.stats,
            options.members.get(),
            options.uring_depth
        );
        state.admin = &*service;
    }
#if FUSE_VERSION >= 312
    std::unique_ptr<fuse_loop_config, decltype(&fuse_loop_cfg_destroy)> pool(
        options.workers > 1 ? fuse_loop_cfg_create() : nullptr,
        fuse_loop_cfg_destroy
    );
    if (options.workers > 1)
    {
        require(pool != nullptr, errc::resource, "cannot allocate FUSE worker pool");
        if (options.clone_fd)
        {
            fuse_loop_cfg_set_clone_fd(pool.get(), 1);
        }
        fuse_loop_cfg_set_max_threads(pool.get(), options.workers);
        fuse_loop_cfg_set_idle_threads(pool.get(), options.workers);
    }
#else
    require(options.workers == 1, errc::invalid, "--workers requires libfuse 3.12 or newer");
#endif
    state.kernel_cache = options.kernel_cache;
    state.parallel_direct = options.parallel_direct;
    state.allow_no_open = !options.read_ahead && (!fs.writable() || (options.no_open && fs.format_version() >= 3));
    // A bounded stat can scan the inode chain and walk an extent tree.
    auto ops = callbacks<mount_state>::operations(options.kernel_cache && !options.bounded);
    char name[] = "shorafs";
    std::string flags = fs.writable() ? "-odefault_permissions" : "-odefault_permissions,ro";
    if (options.fuse_debug)
    {
        flags += ",debug";
    }
#if FUSE_VERSION >= 318
    if (options.uring_depth)
    {
        flags += ",io_uring,io_uring_q_depth=" + std::to_string(options.uring_depth);
    }
#endif
    state.uring = options.uring_depth != 0;
    ops.destroy = [](void* data)
    {
        auto& mount = *static_cast<mount_state*>(data);
        // DESTROY is the last request. A receiver may still be blocked
        // waiting for EOF. Have the dispatching worker end the pool.
        if (mount.session)
        {
            fuse_session_exit(mount.session);
        }
        if (mount.admin)
        {
            mount.admin->stop_sampling();
        }
    };
    ops.init = [](void* data, fuse_conn_info* conn)
    {
        auto& mount = *static_cast<mount_state*>(data);
        if constexpr (mount_state::logged)
        {
            if (mount.fs.writable())
            {
                conn->max_background = 64;
                conn->congestion_threshold = 48;
                conn->max_write = std::min<unsigned>(conn->max_write, mount.fs.max_write());
            }
        }
#if FUSE_VERSION >= 318
        // Preserve the existing worker and buffer bounds even if a
        // process-wide libfuse environment option requests extra queues.
        if (!mount.uring)
        {
            fuse_unset_feature_flag(conn, FUSE_CAP_OVER_IO_URING);
        }
#endif
        if (mount.kernel_cache)
        {
            // Use SETATTR for O_TRUNC so the size, mode and timestamps
            // travel together. Keep the write-through fsync contract.
#if FUSE_VERSION >= 318
            if (mount.parallel_direct)
            {
                fuse_unset_feature_flag(conn, FUSE_CAP_DIRECT_IO_ALLOW_MMAP);
            }
            fuse_unset_feature_flag(conn, FUSE_CAP_WRITEBACK_CACHE);
            fuse_unset_feature_flag(conn, FUSE_CAP_ATOMIC_O_TRUNC);
#else
            conn->want &= ~(FUSE_CAP_WRITEBACK_CACHE | FUSE_CAP_ATOMIC_O_TRUNC);
#endif
            // ENOSYS disables the operation for the entire connection.
            // Writable directory snapshots always need distinct handles.
#if FUSE_VERSION >= 318
            mount.no_open = mount.allow_no_open && fuse_get_feature_flag(conn, FUSE_CAP_NO_OPEN_SUPPORT);
            mount.no_opendir = !mount.fs.writable() && fuse_get_feature_flag(conn, FUSE_CAP_NO_OPENDIR_SUPPORT);
#else
            mount.no_open = mount.allow_no_open && (conn->capable & FUSE_CAP_NO_OPEN_SUPPORT);
            mount.no_opendir = !mount.fs.writable() && (conn->capable & FUSE_CAP_NO_OPENDIR_SUPPORT);
#endif
        }
    };
    std::array<char*, 3> argv{name, flags.data(), nullptr};
    fuse_args args = FUSE_ARGS_INIT(2, argv.data());
    std::unique_ptr<fuse_session, decltype(&fuse_session_destroy)> session(
        fuse_session_new(&args, &ops, sizeof(ops), &state),
        fuse_session_destroy
    );
    fuse_opt_free_args(&args);
    require(session && !fuse_set_signal_handlers(session.get()), errc::io, "FUSE initialization failed");
    const auto mounted = fuse_session_mount(session.get(), directory) == 0;
    int result = -1;
    if (mounted)
    {
        std::optional<cli::attribute_replies> replies;
        try
        {
            if (options.kernel_cache && fs.writable())
            {
                state.replies = &replies.emplace(session.get());
            }
            if (fs.writable() && fs.format_version() >= 3)
            {
                // Files that lost their name before an unclean shutdown.
                const auto hold = state.maintenance.acquire();
                for (const auto ino : fs.orphans())
                {
                    state.refs.add_unlinked(ino);
                }
                reclaim_unlinked(state);
                if (const auto left = state.refs.reclaimable().size())
                {
                    std::cerr << "shorafs: could not reclaim " << left << " unlinked files\n";
                }
            }
            if (service)
            {
                service->start();
            }
        }
        catch (...)
        {
            fuse_session_unmount(session.get());
            fuse_remove_signal_handlers(session.get());
            throw;
        }
        state.session = session.get();
        // Native cache fills can overlap. Filesystem operations and
        // trace samples still run under the maintenance guard.
#if FUSE_VERSION >= 312
        if (mount_state::logged && pool && fs.writable() && !options.classic_loop && !options.clone_fd && !state.uring)
        {
            result = cli::log_loop(session.get(), options.workers, options.receivers ? options.receivers : 1);
        }
        else
        {
            result = pool ? fuse_session_loop_mt(session.get(), pool.get()) : fuse_session_loop(session.get());
        }
#else
        result = fuse_session_loop(session.get());
#endif
        state.session = nullptr;
        if (service)
        {
            service->stop_sampling();
        }
        replies.reset();
        fuse_session_unmount(session.get());
        try
        {
            const auto hold = state.maintenance.acquire();
            if (state.shared_directory)
            {
                fs.close_directory(state.shared_directory, 0);
            }
            state.refs.clear();
            reclaim_unlinked(state);
        }
        catch (...)
        {
            // The caller's final sync reports a failed filesystem.
            std::cerr << "unlinked files stay for the next writable mount\n";
        }
    }
    fuse_remove_signal_handlers(session.get());
    if (service)
    {
        service->finish();
    }
    require(result == 0, errc::io, "FUSE mount or request loop failed");
    return state.window.stats();
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string_view op = argc > 1 ? argv[1] : "";
        if (op == "history")
        {
            return cli::history_client(argc, argv);
        }
        if (op == "cache" || op == "gc")
        {
            return client(argc, argv);
        }
        int first = op == "mount" ? 4 : 3;
        std::size_t cache_bytes = 16_MiB;
        std::size_t index_pages = 0;
        std::size_t split_bytes = 0;
        bool automatic = true;
        bool file_cache_option = false;
        bool merge_flushes = false;
        bool batch_appends = false;
        bool pipeline = false;
        bool align_window = false;
        std::size_t append_window = 0;
        bool pace_resets = false;
        frontend_options frontend;
        file_writeback_options writeback;
        std::vector<std::string> logs;
        bool drain_log = false;
        bool log_direct = false;
        bool no_parallel = false;
        bool workers_set = false;
        std::string tier;
        std::string scratch;
        std::uint64_t scratch_bytes = 0;
        bool cache_edits = false;
        std::size_t audit_nodes = 0;
        std::uint32_t checkpoint_pages = 0;
        std::string stripe_scratch;
        std::uint64_t stripe_bytes = 0;
        bool physical = false;
        bool read_only = false;
        bool direct = false;
        bool random_fills = false;
        bool recent_writes = false;
        bool no_stripes = false;
        std::uint64_t stripe_cache = 0;
        std::uint64_t read_inflight = 0;
        std::uint64_t readahead_window = 0;
        std::uint32_t pages = 0;
        std::uint32_t format = 2;
        std::optional<shora_fs::history_options> history;
        while (first < argc && std::string_view(argv[first]).starts_with("--"))
        {
            std::string_view option = argv[first++];
            if (option == "--linux")
            {
                physical = true;
            }
            else if (op == "mkfs" && option == "--format" && first < argc)
            {
                auto value = number(argv[first++]);
                require(value >= 2 && value <= 4, errc::invalid, "expected --format 2, 3 or 4");
                format = static_cast<std::uint32_t>(value);
            }
            else if (op == "mkfs" && option == "--history-seconds" && first < argc)
            {
                const auto seconds = number(argv[first++]);
                require(
                    !history && seconds && seconds <= INT64_MAX / 1'000'000'000,
                    errc::invalid,
                    "expected one positive --history-seconds within signed nanosecond range"
                );
                history = shora_fs::history_options{.period_ns = seconds * 1'000'000'000};
            }
            else if ((op == "mkfs" || op == "grow") && option == "--metadata-pages" && first < argc)
            {
                auto value = number(argv[first++]);
                require(value && value <= UINT32_MAX, errc::invalid, "invalid metadata page count");
                pages = static_cast<std::uint32_t>(value);
            }
            else if ((op == "mount" || op == "check") && option == "--index-cache-pages" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !index_pages && value && value <= paged_index::max_array_cache_pages,
                    errc::invalid,
                    "expected one --index-cache-pages in [1,65536]"
                );
                index_pages = static_cast<std::size_t>(value);
            }
            else if ((op == "mount" || op == "check") && option == "--bounded")
            {
                require(!frontend.bounded, errc::invalid, "duplicate --bounded");
                frontend.bounded = true;
            }
            else if ((op == "mount" || op == "check") && option == "--write-log" && first < argc)
            {
                require(logs.size() < 2 && argv[first][0], errc::invalid, "expected one or two --write-log files");
                logs.emplace_back(argv[first++]);
            }
            else if ((op == "mount" || op == "check") && option == "--log-direct")
            {
                require(!log_direct, errc::invalid, "duplicate --log-direct");
                log_direct = true;
            }
            else if (op == "mount" && option == "--drain-log")
            {
                require(!drain_log, errc::invalid, "duplicate --drain-log");
                drain_log = true;
            }
            else if (op != "mount")
            {
                throw error(errc::invalid, "invalid member option");
            }
            else if (option == "--split-cache-bytes" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !split_bytes && value >= 4_KiB && value <= 1024_MiB,
                    errc::invalid,
                    "expected one --split-cache-bytes in [4096,1073741824]"
                );
                split_bytes = static_cast<std::size_t>(value);
            }
            else if (option == "--admin" && first < argc)
            {
                require(
                    frontend.admin.empty() && argv[first][0] == '/',
                    errc::invalid,
                    "expected one absolute admin socket"
                );
                frontend.admin = argv[first++];
            }
            else if (option == "--read-only")
            {
                read_only = true;
            }
            else if (option == "--kernel-cache")
            {
                require(!frontend.kernel_cache, errc::invalid, "duplicate --kernel-cache");
                frontend.kernel_cache = true;
            }
            else if (option == "--no-open")
            {
                require(!frontend.no_open, errc::invalid, "duplicate --no-open");
                frontend.no_open = true;
            }
            else if (option == "--batch-appends" || option == "--pipeline-writes")
            {
                require(!per_request_durability, errc::invalid, "batching requires write-back mode");
                batch_appends = true;
                pipeline = pipeline || option == "--pipeline-writes";
            }
            else if (option == "--defer-band-close" || option == "--no-defer-band-close")
            {
                require(
                    frontend.band_close.requested == band_close_mode::automatic,
                    errc::invalid,
                    "specify only one of --defer-band-close and --no-defer-band-close"
                );
                frontend.band_close.requested =
                    option == "--defer-band-close" ? band_close_mode::deferred : band_close_mode::immediate;
            }
            else if (op == "mount" && option == "--align-append-window")
            {
                require(!align_window, errc::invalid, "duplicate --align-append-window");
                align_window = true;
            }
            else if (option == "--append-window-mib" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !append_window && value >= 2 && value <= 8,
                    errc::invalid,
                    "expected one --append-window-mib in [2,8]"
                );
                append_window = static_cast<std::size_t>(value) * 1_MiB;
            }
            else if (op == "mount" && option == "--checkpoint-page-target" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !per_request_durability && !checkpoint_pages && value && value <= UINT32_MAX,
                    errc::invalid,
                    "expected one positive --checkpoint-page-target in write-back mode"
                );
                checkpoint_pages = static_cast<std::uint32_t>(value);
            }
            else if (op == "mount" && option == "--gc-audit-nodes" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !audit_nodes && value >= 256 && value <= 65536,
                    errc::invalid,
                    "expected one --gc-audit-nodes in [256,65536]"
                );
                audit_nodes = static_cast<std::size_t>(value);
            }
            else if (op == "mount" && option == "--stage-tree-cache")
            {
                require(!cache_edits, errc::invalid, "duplicate --stage-tree-cache");
                cache_edits = true;
            }
            else if (option == "--stage" && first + 1 < argc)
            {
                require(!per_request_durability && scratch.empty(), errc::invalid, "staging requires write-back mode");
                scratch = argv[first++];
                scratch_bytes = number(argv[first++]);
                require(!scratch.empty() && scratch_bytes, errc::invalid, "expected new staging path and bytes");
            }
            else if (option == "--stripe-stage" && first + 1 < argc)
            {
                require(!per_request_durability, errc::invalid, "RAID staging requires write-back mode");
                require(stripe_scratch.empty(), errc::invalid, "duplicate RAID staging option");
                stripe_scratch = argv[first++];
                stripe_bytes = number(argv[first++]);
                require(
                    !stripe_scratch.empty() && stripe_bytes >= 8_KiB && stripe_bytes % 4_KiB == 0,
                    errc::invalid,
                    "expected a new RAID staging path and a page-aligned size"
                );
            }
            else if (option == "--tier-direct")
            {
                direct = true;
            }
            else if (op == "mount" && option == "--tier-random")
            {
                random_fills = true;
            }
            else if (op == "mount" && option == "--tier-recent-writes")
            {
                require(!recent_writes, errc::invalid, "duplicate --tier-recent-writes");
                recent_writes = true;
            }
            else if (option == "--no-stripe-cache")
            {
                no_stripes = true;
            }
            else if (option == "--stripe-cache-bytes" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !stripe_cache && value && value <= 1_GiB && value % 4_KiB == 0,
                    errc::invalid,
                    "expected one page-aligned --stripe-cache-bytes in [4096,1073741824]"
                );
                stripe_cache = value;
            }
            else if (option == "--read-inflight-bytes" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !read_inflight && value && value <= 256_MiB && value % 4_KiB == 0,
                    errc::invalid,
                    "expected one page-aligned --read-inflight-bytes in [4096,268435456]"
                );
                read_inflight = value;
            }
            else if (option == "--readahead-window" && first < argc)
            {
                const auto value = number(argv[first++]);
                require(
                    !readahead_window && value && value <= 64_MiB && value % 4_KiB == 0,
                    errc::invalid,
                    "expected one page-aligned --readahead-window in [4096,67108864]"
                );
                readahead_window = value;
            }
            else if (option == "--manual-only")
            {
                file_cache_option = true;
                automatic = false;
            }
            else if (option == "--trace-requests")
            {
                frontend.trace = true;
            }
            else if (option == "--fuse-debug")
            {
                frontend.fuse_debug = true;
            }
            else if (op == "mount" && option == "--nearby-mirror-reads")
            {
                require(!frontend.nearby_mirror_reads, errc::invalid, "duplicate --nearby-mirror-reads");
                frontend.nearby_mirror_reads = true;
            }
            else if (op == "mount" && option == "--join-raid6-reads")
            {
                require(!frontend.join_raid6_reads, errc::invalid, "duplicate --join-raid6-reads");
                frontend.join_raid6_reads = true;
            }
            else if (op == "mount" && (option == "--parallel-reads" || option == "--no-parallel-reads"))
            {
                require(!frontend.parallel_reads && !no_parallel, errc::invalid, "duplicate parallel read policy");
                no_parallel = option == "--no-parallel-reads";
                frontend.parallel_reads = !no_parallel;
            }
            else if (op == "mount" && option == "--retain-read-hints")
            {
                require(!frontend.retain_read_hints, errc::invalid, "duplicate --retain-read-hints");
                frontend.retain_read_hints = true;
            }
            else if (op == "mount" && option == "--member-stats")
            {
                require(!frontend.members, errc::invalid, "duplicate --member-stats");
                frontend.members = std::make_unique<cli::member_stats>();
            }
            else if (op == "mount" && (option == "--request-stats" || option == "--path-stats"))
            {
                require(!frontend.stats, errc::invalid, "specify only one of --request-stats and --path-stats");
                frontend.stats = std::make_unique<cli::request_stats>(option == "--path-stats");
            }
            else if (op == "mount" && option == "--fuse-uring-depth" && first < argc)
            {
#if FUSE_VERSION >= 318
                const auto depth = number(argv[first++]);
                require(
                    !frontend.uring_depth && depth && depth <= 32,
                    errc::invalid,
                    "expected one --fuse-uring-depth from 1 to 32"
                );
                // libfuse allocates a payload buffer per slot per configured
                // CPU, regardless of the classic worker limit or affinity.
                const auto cpus = sysconf(_SC_NPROCESSORS_CONF);
                require(
                    cpus > 0 && depth <= 512U / static_cast<unsigned long>(cpus),
                    errc::resource,
                    "FUSE io_uring exceeds 512 slots"
                );
                frontend.uring_depth = static_cast<unsigned>(depth);
#else
                throw error(errc::unsupported, "--fuse-uring-depth requires libfuse 3.18 or newer");
#endif
            }
            else if (op == "mount" && (option == "--fair-requests" || option == "--adaptive-requests"))
            {
                require(!frontend.fair, errc::invalid, "specify only one of --fair-requests and --adaptive-requests");
                const auto grace =
                    option == "--adaptive-requests" ? cli::fair_requests::poll : std::chrono::milliseconds{};
                frontend.fair = std::make_unique<cli::fair_requests>(grace);
            }
            else if (op == "mount" && option == "--log-receivers" && first < argc)
            {
                const auto count = number(argv[first++]);
                require(!frontend.receivers && count && count <= 2, errc::invalid, "expected 1 or 2 log receivers");
                frontend.receivers = static_cast<unsigned>(count);
            }
            else if (op == "mount" && option == "--classic-loop")
            {
                require(!frontend.classic_loop, errc::invalid, "duplicate --classic-loop");
                frontend.classic_loop = true;
            }
            else if (op == "mount" && option == "--parallel-direct-writes")
            {
                require(!frontend.parallel_direct, errc::invalid, "duplicate --parallel-direct-writes");
                frontend.parallel_direct = true;
            }
            else if (op == "mount" && option == "--clone-fd")
            {
                require(!frontend.clone_fd, errc::invalid, "duplicate --clone-fd");
                frontend.clone_fd = true;
            }
            else if (option == "--workers" && first < argc)
            {
                const auto count = number(argv[first++]);
                require(count && count <= 32, errc::invalid, "expected 1 to 32 FUSE workers");
                frontend.workers = static_cast<unsigned>(count);
                workers_set = true;
            }
            else if (option == "--read-ahead" && first < argc)
            {
                const auto bytes = number(argv[first++]);
                require(bytes <= 8_MiB && bytes % 4096 == 0, errc::invalid, "expected aligned read window up to 8 MiB");
                frontend.read_ahead = bytes;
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
                file_cache_option = true;
                cache_bytes = number(argv[first++]);
            }
            else if (option == "--tier" && first < argc)
            {
                tier = argv[first++];
                require(!tier.empty(), errc::invalid, "expected tier path");
            }
            else
            {
                throw error(errc::invalid, "unknown or incomplete mount option");
            }
        }
        require(!history || format == 4, errc::invalid, "--history-seconds requires --format 4");
        require(!frontend.no_open || frontend.kernel_cache, errc::invalid, "--no-open requires --kernel-cache");
        require(
            !frontend.bounded || (op == "check" || read_only),
            errc::invalid,
            "--bounded requires check or a --read-only mount"
        );
        require(
            !frontend.bounded || (!file_cache_option && !frontend.read_ahead),
            errc::invalid,
            "--bounded does not use file caches or read-ahead"
        );
        if (frontend.uring_depth && !frontend.stats)
        {
            frontend.stats = std::make_unique<cli::request_stats>();
        }
        // Each unlocked hint occupies its callback until the fill completes.
        if (frontend.parallel_reads && !workers_set)
        {
            frontend.workers = 32;
        }
        require(
            !frontend.fair || frontend.workers > 1,
            errc::invalid,
            "both --fair-requests and --adaptive-requests require --workers 2..32"
        );
        require(
            !frontend.clone_fd || (frontend.workers > 1 && !frontend.uring_depth),
            errc::invalid,
            "--clone-fd needs multiple classic workers"
        );
        const bool writable_pipeline = op == "mount" && pipeline && !read_only;
        require(
            frontend.band_close.requested != band_close_mode::deferred || writable_pipeline,
            errc::invalid,
            "--defer-band-close requires writable --pipeline-writes"
        );
        require(!align_window || append_window, errc::invalid, "--align-append-window requires --append-window-mib");
        require(!append_window || pipeline, errc::invalid, "--append-window-mib requires --pipeline-writes");
        const bool native_reads = stripe_cache || read_inflight || readahead_window;
        require(!native_reads || !no_stripes, errc::invalid, "native read options require the stripe cache");
        require(
            !frontend.join_raid6_reads || !no_stripes,
            errc::invalid,
            "--join-raid6-reads requires the stripe cache"
        );
        const bool can_overlap =
            op == "mount" && frontend.workers > 1 && !frontend.read_ahead && !no_stripes && !read_only;
        require(
            !frontend.parallel_reads || can_overlap,
            errc::invalid,
            "--parallel-reads requires a writable mount, multiple workers, stripe cache and no --read-ahead"
        );
        require(
            !frontend.retain_read_hints || frontend.parallel_reads,
            errc::invalid,
            "--retain-read-hints requires --parallel-reads"
        );
        require(
            !cache_edits || (scratch_bytes >= 1_MiB && scratch_bytes % 4_KiB == 0 && pipeline),
            errc::invalid,
            "--stage-tree-cache requires --pipeline-writes and at least 1 MiB of --stage"
        );
        require(
            !audit_nodes || (scratch_bytes >= 16_MiB && scratch_bytes % 4_KiB == 0 && pipeline),
            errc::invalid,
            "--gc-audit-nodes requires --pipeline-writes and at least 16 MiB of --stage"
        );
        require(!direct || !tier.empty(), errc::invalid, "--tier-direct requires --tier");
        require(
            !random_fills || (automatic && !tier.empty() && cache_bytes >= 4_KiB),
            errc::invalid,
            "--tier-random requires --tier and automatic caching with at least one RAM page"
        );
        require(
            !recent_writes
                || (automatic && !tier.empty() && !scratch.empty() && scratch_bytes >= 8_KiB
                    && scratch_bytes % 4_KiB == 0 && cache_bytes >= 4_KiB),
            errc::invalid,
            "--tier-recent-writes requires --stage, --tier and automatic caching"
        );
        require(
            !read_only
                || (stripe_scratch.empty() && scratch.empty() && tier.empty() && !batch_appends && !merge_flushes
                    && !writeback.early && !pace_resets && !checkpoint_pages),
            errc::invalid,
            "read-only mount does not accept external caches or write scheduling"
        );
        require(!physical || (!merge_flushes && !writeback.early), errc::invalid, "file-only writeback options");
        require(!frontend.members || physical, errc::invalid, "--member-stats requires --linux");
        require(
            (scratch.empty() || scratch != tier)
                && (stripe_scratch.empty() || (stripe_scratch != scratch && stripe_scratch != tier)),
            errc::invalid,
            "file and RAID caches need distinct files"
        );
        require(
            (op == "mkfs" || op == "check" || op == "mount" || op == "upgrade" || (op == "grow" && pages))
                && argc > first,
            errc::invalid,
            "usage: shorafs mkfs ID [--linux] [--format 2|3|4] [--history-seconds N] [--metadata-pages N] MEMBERS... "
            "or shorafs grow ID [--linux] --metadata-pages N MEMBERS... "
            "or shorafs upgrade ID [--linux] MEMBERS... or shorafs check ID [--linux] "
            "[--write-log FILE [--write-log FILE]] [--bounded] [--index-cache-pages "
            "N] "
            "MEMBERS... "
            "or shorafs mount ID "
            "DIRECTORY [--linux] [--write-log FILE [--write-log FILE] [--log-direct] [--drain-log]] [--read-only "
            "[--bounded]] "
            "[--admin SOCKET] [--tier FILE] [--tier-direct] "
            "[--tier-random] "
            "[--index-cache-pages N] [--split-cache-bytes N] [--stage NEW_FILE BYTES] [--stage-tree-cache] "
            "[--gc-audit-nodes N] [--checkpoint-page-target N] "
            "[--stripe-stage "
            "NEW_FILE BYTES] "
            "[--batch-appends|--pipeline-writes [--append-window-mib N [--align-append-window]]] "
            "[--defer-band-close|--no-defer-band-close] "
            "[--tier-recent-writes] "
            "[--pace-resets] [--kernel-cache [--no-open|--parallel-direct-writes]] [--fuse-debug] [--trace-requests] "
            "[--request-stats|--path-stats] "
            "[--member-stats] [--workers N [--clone-fd|--classic-loop|--log-receivers N]] "
            "[--fuse-uring-depth "
            "N] "
            "[--fair-requests|--adaptive-requests] [--read-ahead BYTES|--parallel-reads "
            "[--retain-read-hints]|--no-parallel-reads] "
            "[--no-stripe-cache | [--stripe-cache-bytes N] [--read-inflight-bytes N] [--readahead-window N]] "
            "[--nearby-mirror-reads|--join-raid6-reads] MEMBERS..."
        );
        const bool writable = op != "check" && !read_only;
        const auto inspection = frontend.bounded ? shora_fs::mode::bounded_check : shora_fs::mode::check;
        std::vector<std::string> paths(argv + first, argv + argc);
        array_options options;
        require(
            !drain_log || (!logs.empty() && writable),
            errc::invalid,
            "--drain-log needs a writable --write-log mount"
        );
        require(
            !frontend.receivers
                || (writable && !logs.empty() && frontend.workers > 1 && frontend.receivers <= frontend.workers
                    && !frontend.uring_depth && !frontend.clone_fd && !frontend.classic_loop),
            errc::invalid,
            "--log-receivers needs the shared writable log loop and enough workers"
        );
        require(
            !frontend.classic_loop || (writable && !logs.empty() && !frontend.uring_depth && !frontend.clone_fd),
            errc::invalid,
            "--classic-loop needs a writable --write-log mount with the shared FUSE descriptor"
        );
        require(
            !frontend.parallel_direct || (!logs.empty() && writable && frontend.kernel_cache && !frontend.no_open),
            errc::invalid,
            "--parallel-direct-writes needs a writable --write-log --kernel-cache mount with OPEN"
        );
        require(!log_direct || !logs.empty(), errc::invalid, "--log-direct needs --write-log");
        if (!logs.empty())
        {
            require(
                !batch_appends && scratch.empty() && stripe_scratch.empty() && tier.empty() && !merge_flushes
                    && !writeback.early && !pace_resets && !checkpoint_pages
                    && frontend.band_close.requested == band_close_mode::automatic,
                errc::invalid,
                "--write-log excludes staging, external tiers and native write scheduling"
            );
            require(
                !frontend.bounded && !frontend.retain_read_hints && !frontend.nearby_mirror_reads
                    && !frontend.join_raid6_reads && !split_bytes && !no_stripes && !native_reads && !frontend.members
                    && frontend.admin.empty(),
                errc::invalid,
                "--write-log excludes --bounded, native read tuning, --member-stats and --admin"
            );
            auto devices = open_members(paths, physical, writable, op == "mount");
            const auto cache = index_pages ? logged_index_cache{index_pages, index_pages} : logged_index_cache{};
            cli::logged_mount fs(devices, argv[2], logs, writable, cache_bytes, automatic, cache, log_direct);
            if (op == "check")
            {
                fs.check();
                std::cout << "shoraFS check passed, entries=" << fs.entries()
                          << ", format=3, log_block=" << fs.log_block() << '\n';
                return 0;
            }
            // A log sync may arrive behind the very first cold read.
            // Drop the guard for that miss too, even at depth one.
            frontend.parallel_reads = !no_parallel && frontend.workers > 1 && !frontend.read_ahead;
            if (!drain_log)
            {
                fs.allow_fast_close();
            }
            serve(fs, nullptr, argv[2], argv[3], frontend, physical);
            fs.finish(drain_log);
            begin_report(frontend, options);
            if (frontend.stats && frontend.stats->profiling())
            {
                report_reads(fs.read_stats());
            }
            report_fragments(std::cerr, fs.read_stats().fragments);
            fs.report(std::cerr);
            std::cerr << "}\n";
            return 0;
        }
        // Offline changes may retire a journal during writable assembly,
        // before the filesystem can validate its own metadata.
        options.require_clean_history = op == "upgrade" || op == "grow" || op == "mkfs";
        options.retain_read_hints = frontend.retain_read_hints;
        options.nearby_mirror_reads = frontend.nearby_mirror_reads;
        options.join_raid6_reads = frontend.join_raid6_reads;
        options.checkpoint_page_target = checkpoint_pages;
        if (index_pages)
        {
            options.index_cache_pages = index_pages;
            options.index_cache_id = "fs/" + std::string(argv[2]);
        }
        if (stripe_cache || no_stripes)
        {
            options.stripe_cache_bytes = stripe_cache;
        }
        if (read_inflight)
        {
            options.read_inflight_bytes = read_inflight;
        }
        if (readahead_window)
        {
            options.readahead_window = readahead_window;
        }
        if (op == "mount" || op == "upgrade" || op == "grow")
        {
            // Keep read-only mounts on the probe assembly, including legacy
            // media where even closing a writable array could replay a journal.
            auto probe = open_members(paths, physical, false);
            stripe_array source(checkpoint_store::assemble(probe.metadata, false), probe.data, options);
            auto bytes = unframe(source.index_context("fs/" + std::string(argv[2])));
            decoder header{bytes};
            require(header.string() == "shoraFS", errc::corrupt, "missing shoraFS header");
            const auto version = header.u32();
            require(version >= 1 && version <= 4, errc::unsupported, "unknown shoraFS format");
            // A short file read can consume an entire checksum interval,
            // including when it follows a speculative fill.
            options.retain_single_shards = version >= 3 && writable && op == "mount";
            require(!frontend.parallel_reads || version >= 3, errc::invalid, "--parallel-reads requires Format 3 or 4");
            if (!frontend.parallel_reads && !no_parallel && can_overlap && version >= 3)
            {
                const auto unit = source.stripe_bytes() / source.group_info().config.data_members();
                frontend.queued_only = options.stripe_cache_bytes >= unit && options.read_inflight_bytes >= unit;
                frontend.parallel_reads = frontend.queued_only;
            }
            // Large file-backed rings can coalesce more index keys
            // before write admission forces a synchronous commit. Leave
            // at least half the ring for framing and previous groups.
            if (op == "mount" && !physical && !read_only && version >= 3
                && source.journal_layout().region_bytes >= 16_MiB)
            {
                options.commit_hard_bytes = 8_MiB;
            }
            if (version == 4)
            {
                require(op == "mount", errc::unsupported, "Format 4 does not support growth or upgrade");
                require(source.format_version() == 9, errc::unsupported, "Format 4 requires native v9");
                require(!frontend.bounded, errc::unsupported, "Format 4 does not support --bounded");
                require(
                    !batch_appends && scratch.empty() && stripe_scratch.empty() && tier.empty(),
                    errc::unsupported,
                    "Format 4 does not support staging, append batching, pipelining or --tier"
                );
            }
            require(!audit_nodes || version == 3, errc::invalid, "--gc-audit-nodes requires Format 3");
            require(!cache_edits || version == 3, errc::invalid, "--stage-tree-cache requires Format 3");
            require(
                !frontend.nearby_mirror_reads
                    || (version == 3 && source.group_info().config.layout == raid_layout::raid10),
                errc::invalid,
                "--nearby-mirror-reads requires Format 3 on RAID10"
            );
            require(
                !frontend.join_raid6_reads
                    || (version == 3 && source.format_version() == 9
                        && source.group_info().config.layout == raid_layout::raid6),
                errc::invalid,
                "--join-raid6-reads requires Format 3 on native v9 RAID6"
            );
            require(version != 1 || op == "mount", errc::read_only, "format 1 is read-only");
            require(
                !split_bytes || (version == 3 && !read_only),
                errc::invalid,
                "--split-cache-bytes requires writable Format 3"
            );
            require(
                !recent_writes || (version == 3 && !read_only),
                errc::invalid,
                "--tier-recent-writes requires writable Format 3"
            );
            frontend.band_close.resolve(physical, writable_pipeline, version, source.format_version());
            require(!append_window || version == 3, errc::invalid, "--append-window-mib requires writable Format 3");
            if (version == 1 || read_only)
            {
                require(
                    stripe_scratch.empty() && !random_fills && !checkpoint_pages,
                    errc::invalid,
                    "cache options require a writable filesystem"
                );
                const auto access = frontend.bounded ? shora_fs::mode::bounded_read_only : shora_fs::mode::read_only;
                shora_fs reader(source, argv[2], access);
                if (!frontend.bounded)
                {
                    reader.configure_cache(cache_bytes, automatic);
                }
                if (frontend.members)
                {
                    frontend.members->start(probe.data);
                }
                serve(reader, &source, argv[2], argv[3], frontend, physical);
                if (frontend.bounded || frontend.stats || frontend.nearby_mirror_reads || frontend.join_raid6_reads
                    || frontend.members || native_reads || no_stripes)
                {
                    begin_report(frontend, options);
                    std::cerr << "}\n";
                }
                return 0;
            }
        }
        auto devices = open_members(paths, physical, writable, op == "mount", merge_flushes, writeback);
        if (writable && op == "mount")
        {
            if (!stripe_scratch.empty())
            {
                options.stripe_stage = direct_cache_file::create_scratch(stripe_scratch, stripe_bytes);
            }
            options.deferred_reset_limit = 8;
            options.schedule_reclamation = true;
            options.pace_resets = pace_resets;
            options.io = std::make_shared<io::engine>(physical ? io::backend::automatic : io::backend::threads);
        }
        stripe_array array(checkpoint_store::assemble(devices.metadata, writable), devices.data, options);
        if (op == "check")
        {
            cli::scrub_diagnostics(std::cerr, array, argv[2], frontend.bounded);
        }
        if (op == "mkfs" && format == 4)
        {
            require(array.format_version() == 9, errc::unsupported, "Format 4 requires native v9");
            std::cerr << "shorafs: history enabled. Deleted names and contents can remain readable.\n";
        }
        if (op == "mount" && writable && array.rebuild_status())
        {
            while (!fs_jobs::prepare_mount_step(array, argv[2]))
            {
            }
        }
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
                             : inspection,
                op == "mkfs" ? pages : 0,
                format,
                history
            );
            if (op == "grow")
            {
                fs.grow_metadata(pages);
            }
            else if (op == "upgrade")
            {
                fs.upgrade_format(geteuid(), getegid());
            }
            else if (op == "mount")
            {
                std::shared_ptr<record_cache> external;
                if (direct)
                {
                    external = record_cache::open(std::make_shared<direct_cache_file>(tier));
                }
                else if (random_fills || recent_writes)
                {
                    external = record_cache::open(file_device::open(tier, true));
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
                if (random_fills)
                {
                    external->enable_random_fills();
                }
                fs.configure_cache(cache_bytes, automatic, external, recent_writes);
                fs.configure_split_cache(split_bytes);
                if (!scratch.empty())
                {
                    fs.enable_staging(
                        direct_cache_file::create_scratch(scratch, scratch_bytes),
                        cache_edits,
                        audit_nodes
                    );
                }
                if (batch_appends)
                {
                    fs.enable_append_batching(pipeline, append_window, frontend.band_close.deferred, align_window);
                }
                if (frontend.members)
                {
                    frontend.members->start(devices.data);
                }
                const auto window = serve(fs, &array, argv[2], argv[3], frontend, physical);
                fs.sync();
                auto s = fs.staging_stats();
                auto p = fs.stats();
                const auto io = array.concurrency_stats();
                const auto reads = array.read_stats();
                const auto tree = fs.tree_stats();
                auto r = external ? external->stats() : record_cache::statistics{};
                begin_report(frontend, options);
                std::cerr << R"(,"read_repair":)" << cli::read_repair_json(reads, array.group_info().config.members);
                if (fs.format_version() == 4)
                {
                    std::cerr << R"(,"used":)" << p.used << R"(,"kept_history":)" << p.kept_history
                              << R"(,"reclaimable_history":)" << p.reclaimable_history;
                }
                if (frontend.stats && frontend.stats->profiling())
                {
                    report_reads(reads);
                    std::cerr << R"(,"inline_tails":)" << io.inline_tails << R"(,"journal_transactions":)"
                              << io.journal_transactions << R"(,"commit_hard_bytes":)" << options.commit_hard_bytes;
                }
                if (checkpoint_pages)
                {
                    std::cerr << R"(,"checkpoint_page_target":)" << checkpoint_pages;
                }
                if (align_window)
                {
                    std::cerr << R"(,"align_append_window":1)";
                }
                if (append_window)
                {
                    std::cerr << R"(,"append_window_bytes":)" << append_window;
                }
                if (recent_writes)
                {
                    std::cerr << R"(,"tier_recent_writes":1)";
                }
                if (audit_nodes)
                {
                    std::cerr << R"(,"gc_audit_nodes":)" << audit_nodes << R"(,"gc_audit_yields":)" << p.gc_audit_yields
                              << R"(,"gc_audit_resumes":)" << p.gc_audit_resumes << R"(,"gc_audit_invalidations":)"
                              << p.gc_audit_invalidations;
                }
                if (s.cache_edits)
                {
                    std::cerr << R"(,"edit_misses":)" << tree.edit_misses;
                }
                std::cerr << R"(,"read_ahead_bytes":)" << frontend.read_ahead << R"(,"split_cache_bytes":)"
                          << tree.split_cache_bytes << R"(,"split_cache_hits":)" << tree.split_cache_hits
                          << R"(,"split_cache_misses":)" << tree.split_cache_misses << R"(,"split_cache_rejects":)"
                          << tree.split_cache_rejects << R"(,"read_ahead_hits":)" << window.hits
                          << R"(,"read_ahead_fills":)" << window.fills << R"(,"read_ahead_served":)" << window.served
                          << R"(,"read_ahead_peak":)" << window.peak << R"(,"read_ahead_fallbacks":)"
                          << window.fallbacks << R"(,"gc_reads":)" << p.gc_reads << R"(,"gc_extents":)" << p.gc_extents
                          << R"(,"gc_dense_turns":)" << p.gc_dense_turns << R"(,"gc_paced_turns":)" << p.gc_paced_turns
                          << R"(,"gc_pressure_yields":)" << p.gc_pressure_yields << R"(,"handoff_requests":)"
                          << p.handoff_requests << R"(,"handoff_turns":)" << p.handoff_turns
                          << R"(,"handoff_timeouts":)" << p.handoff_timeouts << R"(,"gc_stream_turns":)"
                          << p.stream_turns << R"(,"gc_spare_writes":)" << p.gc_spare_writes << R"(,"dirty":)"
                          << s.dirty << R"(,"peak":)" << s.peak << R"(,"staged":)" << s.staged << R"(,"replaced":)"
                          << s.replaced << R"(,"bypass":)" << s.bypass << R"(,"dirty_hits":)" << s.hits
                          << R"(,"drained":)" << s.drained << R"(,"runs":)" << s.runs << R"(,"proactive":)"
                          << s.proactive << R"(,"pressure":)" << s.pressure << R"(,"failures":)" << s.failures
                          << R"(,"filled":)" << s.filled << R"(,"bypass_overwrites":)" << s.bypass_overwrites
                          << R"(,"packed_runs":)" << s.packed_runs << R"(,"packed_ranges":)" << s.packed_ranges
                          << R"(,"stripe_capacity":)" << stripe_bytes << R"(,"stripe_staged_bytes":)"
                          << io.stripe_staged_bytes << R"(,"stripe_bypass_bytes":)" << io.stripe_bypass_bytes
                          << R"(,"stripe_stage_errors":)" << io.stripe_stage_errors << R"(,"stripe_stage_busy":)"
                          << io.stripe_stage_busy << R"(,"stripe_stage_corrupt":)" << io.stripe_stage_corrupt
                          << R"(,"stripe_pressure_drains":)" << io.stripe_pressure_drains
                          << R"(,"stripe_timed_drains":)" << io.stripe_timed_drains << R"(,"stripe_stage_reads":)"
                          << io.stripe_stage_reads << R"(,"stripe_stage_writes":)" << io.stripe_stage_writes
                          << R"(,"stripe_stage_used_bytes":)" << io.stripe_stage_used_bytes
                          << R"(,"stripe_stage_peak_bytes":)" << io.stripe_stage_peak_bytes << R"(,"pipelined":)"
                          << io.pipelined << R"(,"budget_waits":)" << io.budget_waits << R"(,"checkpoints":)"
                          << io.full_checkpoints << R"(,"checkpoint_max_ns":)" << io.max_checkpoint_ns
                          << R"(,"slot_reads":)" << s.slot_reads << R"(,"slot_writes":)" << s.slot_writes
                          << R"(,"proactive_bytes":)" << s.proactive_bytes << R"(,"threshold":)" << s.threshold
                          << R"(,"cost_ns_per_mib":)" << s.cost_ns_per_mib << R"(,"paced":)" << s.paced
                          << R"(,"stage_tree_cache":)" << s.cache_edits << R"(,"edit_hits":)" << tree.edit_hits
                          << R"(,"unchanged_nodes":)" << tree.unchanged_nodes << R"(,"fast_replacements":)"
                          << s.fast_replacements << R"(,"gc_early_slices":)" << p.early_slices
                          << R"(,"gc_partial_slices":)" << p.partial_slices << R"(,"gc_loans":)" << p.loans
                          << R"(,"gc_partial_loans":)" << p.partial_loans << R"(,"gc_borrowed_bytes":)"
                          << p.borrowed_bytes << R"(,"gc_sync_blocking":)" << p.sync_blocking
                          << R"(,"gc_blocking_request":)" << p.blocking_request << R"(,"gc_blocking_free":)"
                          << p.blocking_free << R"(,"gc_blocking_tail":)" << p.blocking_tail
                          << R"(,"gc_blocking_moved":)" << p.blocking_moved << R"(,"gc_slices":)" << p.slices
                          << R"(,"gc_assists":)" << p.assists << R"(,"gc_yields":)" << p.yields
                          << R"(,"gc_slice_max_us":)" << p.slice_max_us << R"(,"gc_blocking":)" << p.blocking_gc
                          << R"(,"gc_blocking_max_us":)" << p.blocking_max_us << R"(,"gc_read_us":)" << p.gc_read_us
                          << R"(,"gc_publish_us":)" << p.gc_publish_us << R"(,"gc_plan_us":)" << p.gc_plan_us
                          << R"(,"gc_audit_us":)" << p.gc_audit_us << R"(,"gc_resumed_slices":)" << p.gc_resumed_slices
                          << R"(,"gc_stale_hints":)" << p.gc_stale_hints << R"(,"gc_full_plans":)" << p.gc_full_plans
                          << R"(,"gc_fragment_plans":)" << p.gc_fragment_plans << R"(,"gc_fragment_fallbacks":)"
                          << p.gc_fragment_fallbacks << R"(,"gc_predictions":)" << p.gc_predictions
                          << R"(,"gc_prediction_matches":)" << p.gc_prediction_matches << R"(,"gc_prediction_misses":)"
                          << p.gc_prediction_misses << R"(,"capacity":)" << s.capacity << R"(,"resets":)" << p.resets
                          << R"(,"relocated":)" << p.relocated << R"(,"overwrite_calls":)" << p.overwrite_calls
                          << R"(,"overwrite_batches":)" << p.overwrite_batches << R"(,"overwrite_bytes":)"
                          << p.overwrite_bytes << R"(,"gc_move_us":)" << p.move_us << R"(,"gc_barrier_us":)"
                          << p.barrier_us << R"(,"gc_reset_us":)" << p.reset_us << R"(,"gc_publications":)"
                          << p.packed_writes << R"(,"append_calls":)" << p.append_calls << R"(,"append_batches":)"
                          << p.append_batches << R"(,"append_bytes":)" << p.append_bytes << R"(,"syncs":)" << p.syncs
                          << R"(,"drain_ns":)" << p.drain_ns << R"(,"barrier_ns":)" << p.barrier_ns
                          << R"(,"max_drain_ns":)" << p.max_drain_ns << R"(,"max_barrier_ns":)" << p.max_barrier_ns
                          << R"(,"tier_hits":)" << r.hits << R"(,"tier_misses":)" << r.misses << R"(,"tier_writes":)"
                          << r.writes << R"(,"tier_errors":)" << r.errors << R"(,"tier_corrupt":)" << r.corrupt
                          << "}\n";
            }
            else if (fs.writable())
            {
                fs.sync();
            }
            else if (op == "check")
            {
                std::cout << "shoraFS check passed, entries=" << fs.entry_count() << ", format=" << fs.format_version()
                          << '\n';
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
