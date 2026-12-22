#pragma once
// One ublk device: queue threads, growth and teardown.
#include "block_backend.hpp"
#include "volatile_backend.hpp"

#include <chrono>
#include <syncstream>

namespace tau::shora::lab
{
inline bool confirmed_dead(const ublksrv_ctrl_dev_info& prior)
{
    bool exited = prior.ublksrv_pid < 0 || (prior.ublksrv_pid > 0 && kill(prior.ublksrv_pid, 0) < 0 && errno == ESRCH);
    return prior.state == UBLK_S_DEV_DEAD && prior.owner_uid == geteuid() && exited;
}

// Own only registrations this instance successfully added. Construction of all
// backends precedes registration, and partial startup unwinds through this owner.
class ublk_export
{
    io_ring& control_ring_;
    int control_fd_;
    unsigned id_;
    bool measure_;
    bool persistent_, added_ = false;
    file_descriptor character_;
    std::atomic<bool> stop_{false}, failed_{false};
    std::atomic<bool> started_{false};
    std::thread worker_;
    std::unique_ptr<export_backend> backend_;

public:
    ublk_export(
        io_ring& ring,
        int fd,
        unsigned id,
        bool persistent,
        std::unique_ptr<export_backend> backend,
        bool measure = false
    )
        : control_ring_(ring)
        , control_fd_(fd)
        , id_(id)
        , measure_(measure)
        , persistent_(persistent)
        , backend_(std::move(backend))
    {
    }

    ublk_export(const ublk_export&) = delete;
    ublk_export& operator=(const ublk_export&) = delete;

    ~ublk_export()
    {
        cleanup();
    }

    export_backend& backend()
    {
        return *backend_;
    }

    unsigned id() const
    {
        return id_;
    }

    bool failed() const
    {
        return failed_;
    }

    void start(__u64 features, bool probe_grow)
    {
        auto p = backend_->parameters();
        auto required = UBLK_F_USER_COPY | ((p.types & UBLK_PARAM_TYPE_ZONED) ? UBLK_F_ZONED : 0ULL);
        ensure((features & required) == required, "required user-copy/zoned features unavailable");
        ublksrv_ctrl_dev_info info{};
        info.dev_id = id_;
        info.nr_hw_queues = 1;
        info.ublksrv_pid = getpid();
        info.ublksrv_flags = persistent_ ? native_server_marker : 0;
        const auto depth = backend_->queue_depth();
        info.queue_depth = depth;
        info.max_io_buf_bytes = p.basic.max_sectors * 512;
        // Never UBLK_F_USER_RECOVERY (RFC 0023 2.7): completed writes may live only in this process's RAM,
        // so its death must fail the device (EIO, then removal), never re-attach a daemon under a mount.
        info.flags = required | UBLK_F_CMD_IOCTL_ENCODE;
        if (probe_grow)
        {
            ensure(features & update_size_feature, "direct growth feature is absent");
            info.flags |= update_size_feature;
        }
        auto result = admin(control_ring_, control_fd_, UBLK_U_CMD_ADD_DEV, id_, &info, sizeof(info));
        if (result < 0 && persistent_)
        {
            ublksrv_ctrl_dev_info prior{};
            if (admin(control_ring_, control_fd_, UBLK_U_CMD_GET_DEV_INFO, id_, &prior, sizeof(prior)) == 0
                && confirmed_dead(prior) && prior.ublksrv_flags == native_server_marker)
            {
                std::cout << "removing stopped native ublk registration " << id_ << '\n';
                ensure(
                    admin(control_ring_, control_fd_, UBLK_U_CMD_DEL_DEV, id_) == 0,
                    "remove stopped native device failed"
                );
                result = admin(control_ring_, control_fd_, UBLK_U_CMD_ADD_DEV, id_, &info, sizeof(info));
            }
        }
        if (result < 0)
        {
            throw std::runtime_error("add device failed: " + std::to_string(result));
        }
        added_ = true;
        auto path = "/dev/ublkc" + std::to_string(id_);
        for (int tries = 0; tries < 100 && character_.fd < 0; ++tries)
        {
            character_.fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
            if (character_.fd < 0)
            {
                usleep(10000);
            }
        }
        ensure(character_.fd >= 0, "cannot open ublk character device");
        ensure(
            admin(control_ring_, control_fd_, UBLK_U_CMD_SET_PARAMS, id_, &p, sizeof(p)) == 0,
            "set device parameters failed"
        );
        auto ready = std::make_shared<std::promise<void>>();
        auto future = ready->get_future();
        worker_ = std::thread(
            [this, ready, depth]
            {
                bool initialized = false;
                void* mapping = MAP_FAILED;
                try
                {
                    io_ring queue;
                    mapping = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, character_.fd, UBLKSRV_CMD_BUF_OFFSET);
                    ensure(mapping != MAP_FAILED, "descriptor mmap failed");
                    const auto* descriptors = static_cast<const ublksrv_io_desc*>(mapping);
                    for (unsigned tag = 0; tag < depth; ++tag)
                    {
                        submit(queue, character_.fd, tag, false);
                    }
                    ensure(io_uring_submit(&queue.ring) == static_cast<int>(depth), "initial fetch submission failed");
                    ready->set_value();
                    initialized = true;
                    std::vector<unsigned> pending;
                    const bool async = backend_->asynchronous();
                    const bool translated = dynamic_cast<block_export_backend*>(backend_.get()) != nullptr;
                    auto report = [&](unsigned tag, int result)
                    {
                        if (result < 0)
                        {
                            const auto& io = descriptors[tag];
                            std::cerr << "I/O error: device=" << id_ << " op=" << (io.op_flags & 0xff)
                                      << " sector=" << io.start_sector << " sectors=" << io.nr_sectors
                                      << " result=" << result << '\n';
                        }
                    };
                    // Measure one synchronous completion submission at a time. Include polling
                    // and a declined batch in the first dispatch. Exclude idle fetch waits.
                    using clock = std::chrono::steady_clock;
                    auto begin = clock::time_point{};
                    auto first = begin;
                    std::size_t ready = 0;
                    std::size_t count = 0;
                    auto dispatched = [&](bool batch)
                    {
                        if (!measure_)
                        {
                            return;
                        }
                        const auto end = clock::now();
                        if (end - begin >= std::chrono::milliseconds(100) || (!batch && ready > 1))
                        {
                            using namespace std::chrono;
                            const auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
                            std::osyncstream(std::cout)
                                << "block_queue end_unix_ns=" << ns
                                << " elapsed_ns=" << duration_cast<nanoseconds>(end - begin).count()
                                << " held_ns=" << (batch ? 0 : duration_cast<nanoseconds>(end - first).count())
                                << " ready=" << ready << " completed=" << count << " batch=" << batch << '\n';
                        }
                        begin = clock::now();
                        ready = pending.size();
                        count = 0;
                    };
                    // Keep serving owned tags during STOP_DEV: the kernel waits
                    // for them before it cancels outstanding fetches.
                    while (true)
                    {
                        if (measure_)
                        {
                            begin = clock::now();
                            ready = pending.size();
                            count = 0;
                        }
                        bool progress = !async && !stop_ && backend_->poll();
                        while (!stop_ && pending.size() >= 2)
                        {
                            const auto results = backend_->batch(character_.fd, pending, descriptors);
                            if (results.empty())
                            {
                                break;
                            }
                            for (std::size_t i = 0; i < results.size(); ++i)
                            {
                                submit(queue, character_.fd, pending[i], true, results[i], 0);
                            }
                            pending.erase(pending.begin(), pending.begin() + results.size());
                            ensure(io_uring_submit(&queue.ring) >= 0, "batch completion submission failed");
                            count = results.size();
                            dispatched(true);
                        }
                        bool submitted = false;
                        bool busy = false;
                        bool replan = false;
                        if (async)
                        {
                            // One request per tag (RFC 0023 S1-16): started in fetch order, committed from
                            // take() once its `done` ran, in any order. A stopping device fails what it has
                            // not started; what is in flight completes first, as Linux waits for it.
                            for (const auto tag : pending)
                            {
                                if (stop_)
                                {
                                    submit(queue, character_.fd, tag, true, -EIO, 0);
                                    submitted = true;
                                }
                                else
                                {
                                    backend_->start(character_.fd, tag, descriptors[tag]);
                                }
                            }
                            pending.clear();
                            busy = backend_->poll();
                            for (const auto& done : backend_->take(character_.fd))
                            {
                                report(done.tag, done.result);
                                submit(queue, character_.fd, done.tag, true, done.result, done.append);
                                submitted = true;
                            }
                        }
                        else
                        {
                            submitted = tau::shora::lab::drain_pending(
                                pending,
                                descriptors,
                                [&] { return static_cast<bool>(stop_); },
                                [&](const auto& io) { return backend_->ready(io); },
                                [&](const auto& before, const auto& after)
                                { return backend_->conflicts(before, after); },
                                [&](unsigned tag, const auto& io)
                                {
                                    tau::shora::lab::completion out;
                                    out.result = backend_->process(character_.fd, tag, io, out.append);
                                    return out;
                                },
                                [&](unsigned tag, const auto&, const auto& out)
                                {
                                    if (measure_ && count++ == 0)
                                    {
                                        first = clock::now();
                                    }
                                    report(tag, out.result);
                                    submit(queue, character_.fd, tag, true, out.result, out.append);
                                },
                                translated ? &replan : nullptr
                            );
                        }
                        if (submitted)
                        {
                            ensure(io_uring_submit(&queue.ring) >= 0, "completion submission failed");
                            if (!async)
                            {
                                dispatched(false);
                            }
                        }
                        // A poisoned array fails the device (RFC 0023 2.7): its requests already fail with
                        // EIO; the main thread now stops every export, and Linux removes the disk.
                        if (!stop_ && !failed_ && backend_->failed())
                        {
                            std::cerr << "/dev/ublkb" << id_
                                      << ": array poisoned or a completion failed; failing the device" << '\n';
                            failed_ = true;
                        }
                        // The suffix is already owned. Do not wait for a new
                        // fetch before retrying it (the client may be idle).
                        if (replan)
                        {
                            continue;
                        }
                        // Requests in flight are delivered only by polling the array on this thread, which
                        // nothing wakes: every 100 us while any is in flight (RFC 0023 7.5).
                        __kernel_timespec timeout{
                            0,
                            busy                                 ? 100000
                            : (progress || backend_->buffered()) ? 1000000
                                                                 : 100000000
                        };
                        io_uring_cqe* cqe = nullptr;
                        int ret = io_uring_wait_cqe_timeout(&queue.ring, &cqe, &timeout);
                        if (ret == -ETIME || ret == -EINTR)
                        {
                            continue;
                        }
                        ensure(ret == 0, "I/O wait failed");
                        bool aborted = false;
                        do
                        {
                            auto tag = static_cast<unsigned>(cqe->user_data);
                            auto result = cqe->res;
                            io_uring_cqe_seen(&queue.ring, cqe);
                            if (result == UBLK_IO_RES_ABORT)
                            {
                                aborted = true;
                                break;
                            }
                            ensure(
                                result == UBLK_IO_RES_OK && tag < depth
                                    && std::find(pending.begin(), pending.end(), tag) == pending.end(),
                                "unexpected fetch completion"
                            );
                            pending.push_back(tag);
                        } while (io_uring_peek_cqe(&queue.ring, &cqe) == 0);
                        if (aborted)
                        {
                            if (!stop_)
                            {
                                failed_ = true;
                            }
                            break;
                        }
                    }
                }
                catch (const std::exception& error)
                {
                    if (!initialized)
                    {
                        ready->set_exception(std::current_exception());
                    }
                    else
                    {
                        std::cerr << "ublk worker failed: " << error.what() << '\n';
                        failed_ = true;
                    }
                }
                // Every request in flight completes on this thread before its tag buffers can go away.
                backend_->quiesce();
                if (mapping != MAP_FAILED)
                {
                    munmap(mapping, 4096);
                }
                if (started_ && !stop_)
                {
                    stopped = 1;
                }
            }
        );
        future.get();
        ensure(
            admin(control_ring_, control_fd_, UBLK_U_CMD_START_DEV, id_, nullptr, 0, getpid()) == 0,
            "start device failed"
        );
        started_ = true;
    }

    void announce() const
    {
        std::cout << "/dev/ublkb" << id_
                  << (persistent_ ? " ready; persistent native file members" : " ready; VOLATILE M0 LAB ONLY")
                  << "; pid=" << getpid() << '\n';
    }

    void stop() noexcept
    {
        if (!added_ || stop_.exchange(true))
        {
            return;
        }
        try
        {
            (void)admin(control_ring_, control_fd_, UBLK_U_CMD_STOP_DEV, id_);
        }
        catch (const std::exception& error)
        {
            std::cerr << "stop device " << id_ << ": " << error.what() << '\n';
        }
    }

    void cleanup() noexcept
    {
        stop();
        if (worker_.joinable())
        {
            worker_.join();
        }
        if (character_.fd >= 0)
        {
            close(character_.fd);
            character_.fd = -1;
        }
        if (added_)
        {
            try
            {
                if (admin(control_ring_, control_fd_, UBLK_U_CMD_DEL_DEV, id_) < 0)
                {
                    std::cerr << "delete device failed: " << id_ << '\n';
                }
            }
            catch (const std::exception& error)
            {
                std::cerr << "delete device " << id_ << ": " << error.what() << '\n';
            }
            added_ = false;
        }
    }
};
} // namespace tau::shora::lab
