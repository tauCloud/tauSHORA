#pragma once
#include <tau/shora/array/stripe_array.hpp>

#include <algorithm>
#include <future>

namespace tau::shora::lab
{
// Pending and submitted runs are contiguous in one admitted zone. The volume
// lease prevents another writer from changing the durable prefix.
class native_write_buffer
{
public:
    struct statistics
    {
        std::uint64_t runs = 0, bytes = 0;
        std::size_t largest = 0;
    };

private:
    statistics stats_;
    stripe_array& array_;
    std::string volume_;
    std::shared_ptr<void> lease_;
    const std::size_t limit_;
    stripe_verification verification_;
    const std::uint64_t zone_length_;
    std::mutex mutex_;
    byte_buffer pending_;
    std::uint64_t start_ = 0;
    bool failed_ = false;
    byte_buffer spare_;
    std::future<byte_buffer> in_flight_;
    stripe_zone_report submitted_{};
    std::size_t submitted_bytes_ = 0;

    void account(std::size_t bytes)
    {
        ++stats_.runs;
        stats_.bytes += bytes;
        stats_.largest = std::max(stats_.largest, bytes);
    }

    void wait_for_submission()
    {
        require(!failed_, errc::io, "write cache needs recovery");
        if (!in_flight_.valid())
        {
            return;
        }
        try
        {
            auto reusable = in_flight_.get();
            if (pending_.empty())
            {
                pending_.swap(reusable);
            }
            else
            {
                spare_.swap(reusable);
            }
        }
        catch (...)
        {
            failed_ = true;
            throw;
        }
        account(submitted_bytes_);
    }

    void commit()
    {
        wait_for_submission();
        if (pending_.empty())
        {
            return;
        }
        try
        {
            array_.write_volume(volume_, start_, pending_, lease_, nullptr, verification_);
        }
        catch (...)
        {
            failed_ = true;
            throw;
        }
        account(pending_.size());
        pending_.clear();
    }

    void submit(stripe_zone_report report)
    {
        wait_for_submission(); // Only one transaction can extend the certified prefix.
        submitted_bytes_ = pending_.size();
        report.wp = start_ + submitted_bytes_ / array_.block_size();
        submitted_ = report;
        try
        {
            in_flight_ = std::async(
                std::launch::async | std::launch::deferred,
                [this, start = start_, data = std::move(pending_)]() mutable
                {
                    array_.write_volume(volume_, start, data, lease_, nullptr, verification_);
                    data.clear();
                    return std::move(data);
                }
            );
        }
        catch (...)
        {
            failed_ = true;
            throw;
        }
        pending_.swap(spare_);
    }

public:
    native_write_buffer(
        stripe_array& array,
        std::string volume,
        std::shared_ptr<void> lease,
        stripe_verification verification = stripe_verification::on_commit,
        std::size_t batch_bytes = 64U << 20
    )
        : array_(array)
        , volume_(std::move(volume))
        , lease_(std::move(lease))
        , limit_(std::min(batch_bytes, array.stripe_write_limit(verification)))
        , verification_(verification)
        , zone_length_(array.report_volume_zone(volume_, 0).length)
    {
        require(array.writable(), errc::invalid, "native write cache requires a writable volume");
        require(
            verification_ == stripe_verification::on_commit
                || (array.group_info().config.layout == raid_layout::stripe && array.checksum_stats().has_value()),
            errc::invalid,
            "verify-on-read requires a paged checksum index"
        );
        require(limit_ >= 1_MiB, errc::invalid, "native batch must accept a full frontend request");
        pending_.reserve(limit_);
    }

    statistics stats()
    {
        std::scoped_lock lock(mutex_);
        return stats_;
    }

    void flush()
    {
        std::scoped_lock lock(mutex_);
        commit();
        array_.flush();
    }

    // LBAs and the returned append location use the array's logical block size.
    std::uint64_t write(std::uint64_t lba, std::span<const std::uint8_t> data, bool append, bool fua)
    {
        return write_from(
            lba,
            data.size(),
            append,
            fua,
            [&](std::span<std::uint8_t> dest) { std::copy(data.begin(), data.end(), dest.begin()); }
        );
    }

    // Fill the owned buffer directly from a ublk tag. Failed copies cannot
    // advance the visible write pointer or enter a later FUA transaction.
    template <class Fill>
    std::uint64_t write_from(std::uint64_t lba, std::size_t size, bool append, bool fua, Fill fill)
    {
        std::scoped_lock lock(mutex_);
        require(!failed_, errc::io, "write cache needs recovery");
        auto bs = array_.block_size();
        require(size != 0 && size % bs == 0 && size <= limit_, errc::invalid, "invalid buffered write size");
        const auto zone = lba / zone_length_;
        require(!append || lba % zone_length_ == 0, errc::bounds, "invalid buffered append zone address");
        if (in_flight_.valid()
            && (zone != submitted_.start / zone_length_
                || in_flight_.wait_for(std::chrono::seconds(0)) == std::future_status::ready))
        {
            wait_for_submission();
        }
        // While a full batch is being certified, the lease protects the
        // admitted zone. Looking up its report would wait on the array mutex.
        auto report = submitted_;
        if (!in_flight_.valid())
        {
            report = array_.report_volume_zone(volume_, zone);
        }
        if (!pending_.empty() && start_ / zone_length_ != zone)
        {
            commit();
        }
        auto wp = pending_.empty() ? report.wp : start_ + pending_.size() / bs;
        require(
            report.state != zone_state::full && (append || wp == lba) && wp <= report.start + report.capacity
                && size / bs <= report.start + report.capacity - wp,
            errc::bounds,
            "buffered write pointer or capacity mismatch"
        );
        if (report.state != zone_state::implicit_open && report.state != zone_state::explicit_open)
        {
            // Admit a new or closed zone through the ordinary resource checks
            // before acknowledging a later volatile append to this zone.
            byte_buffer data(size);
            fill(std::span(data));
            array_.write_volume(volume_, wp, data, lease_, nullptr, verification_, fua);
            return wp;
        }
        if (size > limit_ - pending_.size())
        {
            commit();
        }
        if (pending_.empty())
        {
            start_ = wp;
        }
        if (pending_.capacity() < limit_)
        {
            pending_.reserve(limit_);
        }
        const auto previous = pending_.size();
        pending_.resize(previous + size);
        try
        {
            fill(std::span(pending_).subspan(previous));
        }
        catch (...)
        {
            pending_.resize(previous);
            throw;
        }
        if (fua || wp + size / bs == report.start + report.capacity)
        {
            commit();
            if (fua)
            {
                // A native write completes before it is durable (RFC 0023 2.2): FUA commits it.
                array_.flush();
            }
        }
        else if (pending_.size() == limit_)
        {
            if (verification_ == stripe_verification::on_read)
            {
                submit(report);
            }
            else
            {
                commit();
            }
        }
        return wp;
    }
};
} // namespace tau::shora::lab
