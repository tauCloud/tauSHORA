#pragma once
// ublk control commands, io_uring submission and signal state.
#include <tau/shora/block/block_volume.hpp>
#include <tau/shora/control/control.hpp>
#include <tau/shora/device/file_device.hpp>
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/frontend/dispatch.hpp>
#include "../common/pool_balance_json.hpp"
#include "native_write_buffer.hpp"
#include "pool_zone_budget.hpp"
#include "ublk_pending.hpp"
#include "ublk_read_workers.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <liburing.h>
#include <linux/blkzoned.h>
#include <linux/falloc.h>
#include <linux/ublk_cmd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace tau::shora::lab
{
inline constexpr unsigned default_depth = 16, buffer_size = 128_KiB;
inline constexpr std::uint64_t zone_sectors = 64ULL * 1024 * 2;
inline constexpr std::uint64_t total_sectors = 1024ULL * 1024 * 2;
inline constexpr std::uint64_t native_server_marker = 0x74617553484f5241ULL;
static_assert(std::atomic<std::sig_atomic_t>::is_always_lock_free);
inline std::atomic<std::sig_atomic_t> stopped{0};
inline std::atomic<std::sig_atomic_t> grow_requested{0};
inline std::atomic<std::sig_atomic_t> resume_requested{0};

inline void signal_stop(int)
{
    stopped = 1;
}

inline void signal_grow(int)
{
    grow_requested = 1;
}

inline void signal_resume(int)
{
    resume_requested = 1;
}

// Linux 6.16 UAPI values; keep building with Debian 13's baseline headers.
inline constexpr std::uint64_t update_size_feature = 1ULL << 10;
inline constexpr unsigned update_size_command = _IOWR('u', 0x15, ublksrv_ctrl_cmd);

inline void ensure(bool ok, const char* message)
{
    if (!ok)
    {
        throw std::runtime_error(message);
    }
}

struct io_ring
{
    io_uring ring{};

    io_ring()
    {
        ensure(io_uring_queue_init(32, &ring, IORING_SETUP_SQE128) == 0, "io_uring setup failed");
    }

    ~io_ring()
    {
        io_uring_queue_exit(&ring);
    }

    io_ring(const io_ring&) = delete;
    io_ring& operator=(const io_ring&) = delete;
};

struct file_descriptor
{
    int fd = -1;

    explicit file_descriptor(int value = -1)
        : fd(value)
    {
    }

    file_descriptor(const file_descriptor&) = delete;
    file_descriptor& operator=(const file_descriptor&) = delete;

    ~file_descriptor()
    {
        if (fd >= 0)
        {
            close(fd);
        }
    }
};

// liburing allocates 128-byte entries for IORING_SETUP_SQE128, although its
// returned pointer names the 64-byte base type. Keep this bounded copy separate
// so GCC does not infer the smaller base-object allocation when inlining.
[[gnu::noinline]] inline void copy_admin_command(void* allocation, const ublksrv_ctrl_cmd& command)
{
    static_assert(sizeof(io_uring_sqe) == 64 && sizeof(command) <= 128 - offsetof(io_uring_sqe, cmd));
    std::memcpy(static_cast<std::byte*>(allocation) + offsetof(io_uring_sqe, cmd), &command, sizeof(command));
}

inline int admin(
    io_ring& ring,
    int fd,
    unsigned op,
    unsigned id,
    void* buffer = nullptr,
    unsigned len = 0,
    std::uint64_t data = 0
)
{
    auto* sqe = io_uring_get_sqe(&ring.ring);
    ensure(sqe, "admin SQ full");
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = fd;
    sqe->cmd_op = op;
    ublksrv_ctrl_cmd cmd{};
    cmd.dev_id = id;
    cmd.queue_id = UINT16_MAX;
    cmd.addr = reinterpret_cast<std::uintptr_t>(buffer);
    cmd.len = static_cast<__u16>(len);
    cmd.data[0] = data;
    copy_admin_command(sqe, cmd);
    int ret;
    do
    {
        ret = io_uring_submit_and_wait(&ring.ring, 1);
    } while (ret == -EINTR);
    ensure(ret >= 0, "admin submission failed");
    io_uring_cqe* cqe = nullptr;
    ensure(io_uring_wait_cqe(&ring.ring, &cqe) == 0, "admin completion failed");
    ret = cqe->res;
    io_uring_cqe_seen(&ring.ring, cqe);
    return ret;
}

inline void submit(io_ring& ring, int fd, unsigned tag, bool commit, int result = 0, std::uint64_t append = 0)
{
    auto* sqe = io_uring_get_sqe(&ring.ring);
    ensure(sqe, "I/O SQ full");
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = fd;
    sqe->cmd_op = commit ? UBLK_U_IO_COMMIT_AND_FETCH_REQ : UBLK_U_IO_FETCH_REQ;
    ublksrv_io_cmd cmd{};
    cmd.tag = static_cast<__u16>(tag);
    cmd.result = result;
    cmd.zone_append_lba = append;
    std::memcpy(sqe->cmd, &cmd, sizeof(cmd));
    sqe->user_data = tag;
}
} // namespace tau::shora::lab
