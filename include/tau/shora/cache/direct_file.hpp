#pragma once
// Clean records or disposable staging pages without the host
// page cache. Bootstrap validation and the exclusive lease stay with file_device.
#include <tau/shora/cache/record_cache.hpp>
#include <tau/shora/device/file_device.hpp>

#include <algorithm>
#include <array>
#include <cerrno>

#include <fcntl.h>
#include <unistd.h>

namespace tau::shora
{
class direct_cache_file final : public storage_device
{
    static constexpr auto page = record_cache::page_size, slot = record_cache::slot_size;
    std::shared_ptr<file_device> file_;
    // Serialized by record_cache. Count distinct slot headers written since
    // attachment, including slots that may since have become stale.
    bool scratch_ = false;
    std::vector<bool> written_;
    std::uint64_t touched_ = 0;

    void check(std::uint64_t offset, std::size_t count) const
    {
        require(
            offset % page == 0
                && (scratch_ ? count && count <= 64_KiB && count % page == 0 : count == page || count == slot)
                && offset <= size() && count <= size() - offset,
            errc::bounds,
            "invalid direct cache I/O"
        );
    }

public:
    explicit direct_cache_file(const std::string& path)
        : direct_cache_file(file_device::open(path, true), false)
    {
    }

    // Never reopen a prior staging file or attach it as a record cache.
    static std::shared_ptr<direct_cache_file> create_scratch(const std::string& path, std::uint64_t bytes)
    {
        require(bytes >= 2 * page && bytes % page == 0, errc::invalid, "invalid staging size");
        auto file = file_device::create(path, bytes);
        require(
            ::posix_fallocate(file->descriptor(), file_device::data_offset, static_cast<off_t>(bytes)) == 0,
            errc::no_space,
            "cannot reserve staging space"
        );
        return std::shared_ptr<direct_cache_file>(new direct_cache_file(std::move(file), true));
    }

private:
    direct_cache_file(std::shared_ptr<file_device> file, bool scratch)
        : file_(std::move(file))
        , scratch_(scratch)
    {
        if (!scratch_)
        {
            require(size() >= record_cache::header_size + slot && size() % slot == 0, errc::invalid, "cache size");
            written_.resize((size() - record_cache::header_size) / slot);
        }
        const int fd = file_->descriptor();
        const int flags = ::fcntl(fd, F_GETFL);
        require(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_DIRECT) == 0, errc::io, "direct cache unavailable");
    }

public:
    std::uint64_t touched() const
    {
        return touched_;
    }

    const std::string& identity() const override
    {
        return file_->identity();
    }

    std::uint64_t size() const override
    {
        return file_->size();
    }

    bool write_enabled() const override
    {
        return file_->write_enabled();
    }

    byte_buffer read(std::uint64_t offset, std::size_t count) const override
    {
        check(offset, count);
        // Only the prefix filled by pread or copy is consumed, after checking its exact size.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
        alignas(page) std::array<std::uint8_t, 64_KiB> buffer;
        ssize_t n;
        do
        {
            n = ::pread(
                file_->descriptor(),
                buffer.data(),
                count,
                static_cast<off_t>(file_device::data_offset + offset)
            );
        } while (n < 0 && errno == EINTR);
        require(std::cmp_equal(n, count), errc::io, "short direct cache read");
        return {buffer.data(), buffer.data() + count};
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        require(write_enabled(), errc::read_only, "inherited cache file");
        check(offset, data.size());
        require(
            scratch_
                || (offset >= record_cache::header_size
                    && (data.size() == page || (data.size() == slot && offset % slot == 0))),
            errc::bounds,
            "expected a cache page"
        );
        // Only the prefix filled by pread or copy is consumed, after checking its exact size.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
        alignas(page) std::array<std::uint8_t, 64_KiB> buffer;
        std::ranges::copy(data, buffer.begin());
        ssize_t n;
        do
        {
            n = ::pwrite(
                file_->descriptor(),
                buffer.data(),
                data.size(),
                static_cast<off_t>(file_device::data_offset + offset)
            );
        } while (n < 0 && errno == EINTR);
        require(std::cmp_equal(n, data.size()), errc::io, "short direct cache write");
        if (scratch_)
        {
            return;
        }
        auto index = (offset - record_cache::header_size) / slot;
        if (offset % slot == 0 && !written_[index])
        {
            written_[index] = true;
            ++touched_;
        }
    }

    void flush() override
    {
        file_->flush();
    }
};
} // namespace tau::shora
