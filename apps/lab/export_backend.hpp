#pragma once
// Interface between the ublk queue loop and a storage backend.
#include "ublk_device.hpp"
#include "ublk_tags.hpp"

namespace tau::shora::lab
{
// What a persistent export advertises (RFC 0023 2.7): writes complete before they are durable, so a volatile
// write cache whose FLUSH and FUA reach the array. The D8 build makes every write durable on completion and
// advertises neither (2.5).
inline constexpr __u32 cache_attributes =
    tau::shora::per_request_durability ? 0U : static_cast<__u32>(UBLK_ATTR_VOLATILE_CACHE | UBLK_ATTR_FUA);

class export_backend
{
public:
    static constexpr int deferred = tau::shora::lab::deferred_io; // Internal result, never sent to Linux.
    virtual ~export_backend() = default;

    virtual unsigned queue_depth() const
    {
        return default_depth;
    }

    // The queue should wake promptly to service a partially filled batch.
    virtual bool buffered() const
    {
        return false;
    }

    virtual bool poll()
    {
        return false;
    }

    virtual std::vector<int> batch(int, std::span<const unsigned>, const ublksrv_io_desc*)
    {
        return {};
    }

    virtual bool conflicts(const ublksrv_io_desc&, const ublksrv_io_desc&) const
    {
        return false;
    }

    virtual int process(int cfd, unsigned tag, const ublksrv_io_desc& io, std::uint64_t& append) = 0;

    // The asynchronous service (RFC 0023 S1-16). Such a backend starts each fetched tag, and take() hands
    // the tag back once its request completed; poll() delivers completions on the queue thread and returns
    // whether anything is in flight, and quiesce() waits for all of it before the queue thread exits.
    virtual bool asynchronous() const
    {
        return false;
    }

    virtual void start(int, unsigned, const ublksrv_io_desc&)
    {
    }

    virtual std::vector<tag_result> take(int)
    {
        return {};
    }

    virtual void quiesce() noexcept
    {
    }

    // The device must fail (RFC 0023 2.7): an array behind the export is poisoned.
    virtual bool failed() const
    {
        return false;
    }

    virtual void grow()
    {
        throw std::runtime_error("backend does not support direct growth");
    }

    virtual ublk_params parameters() const = 0;

    virtual void maintain()
    {
    }

    virtual void finish()
    {
    }

    // The clean shutdown of the arrays behind the export (RFC 0023 7.4), after every export finished.
    // Exports may share arrays; closing twice is harmless.
    virtual void close()
    {
    }

    virtual bool ready(const ublksrv_io_desc&)
    {
        return true;
    }

    virtual void resume_maintenance()
    {
        throw std::runtime_error("backend has no persistent rebuild");
    }
};
} // namespace tau::shora::lab
