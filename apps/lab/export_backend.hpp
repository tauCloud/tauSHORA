#pragma once
// Interface between the ublk queue loop and a storage backend.
#include "ublk_device.hpp"

namespace tau::shora::lab
{
class export_backend
{
public:
    static constexpr int deferred = tau::shora::lab::deferred_io; // Internal result, never sent to Linux.
    virtual ~export_backend() = default;

    virtual unsigned queue_depth() const
    {
        return default_depth;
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
