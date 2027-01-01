#pragma once
#include <tau/shora/device/device.hpp>

#include <atomic>
#include <mutex>

namespace tau::shora
{
// Ordinary create/open accept only regular files. Only the log entry
// points can claim an exclusive, dedicated Linux block namespace.
class file_device final
    : public storage_device
    , public direct_access
{
public:
    static constexpr std::uint64_t header_size = 4096;
    static constexpr std::uint64_t data_offset = 2 * header_size;
    static std::shared_ptr<file_device> create(const std::string& path, std::uint64_t bytes);
    static std::shared_ptr<file_device> open(const std::string& path, bool writable = false);
    static std::shared_ptr<file_device> open_log(const std::string& path, bool writable, bool direct = false);
    static void initialize_block_log(const std::string& path, std::uint64_t bytes);
    static std::shared_ptr<file_device> create_allocated_log(const std::string& path, std::uint64_t bytes);
    ~file_device() override;

    const std::string& identity() const override
    {
        return identity_;
    }

    std::uint64_t size() const override
    {
        return size_;
    }

    bool write_enabled() const override;

    bool concurrent_reads() const override
    {
        return true; // pread uses an explicit offset and a private buffer.
    }

    bool is_zero(std::uint64_t offset, std::uint64_t length) const override;
    byte_buffer read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override;
    void flush() override;
    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> bytes) override;

    bool independent_member_io() const override
    {
        return log_;
    }

    // For managed writes only. All descriptor writes must report end_write.
    void flush_adjacent();
    void flush_data(bool merge, bool probe, flush_sample* sample);

    struct writeback_stats
    {
        std::uint64_t calls = 0, bytes = 0, dropped = 0, submit_ns = 0;
    };

    // Configure before sharing a writable file. The hook is for deterministic
    // tests immediately before the worker submits a dirty range.
    void start_writeback(std::function<void()> before_issue = {});
    void hint_writeback(std::uint64_t offset, std::size_t length);
    writeback_stats writeback_counters() const;

    std::uint64_t merged_flushes() const
    {
        return merged_.load();
    }

    // Range FUA for journal replicas. Never advances a whole-file flush mark.
    void write_data_sync(std::uint64_t offset, std::span<const std::uint8_t> bytes);

    std::uint64_t range_writes() const
    {
        return range_writes_.load();
    }

    std::uint32_t physical_block_size() const override;

    // Buffered descriptor access; a direct flush keeps the counters below.
    int descriptor() const override
    {
        return fd_;
    }

    std::uint32_t alignment() const override
    {
        return alignment_;
    }

    std::uint32_t write_band(std::uint64_t /*offset*/) const override
    {
        return no_band;
    }

    std::uint64_t begin_read(std::uint64_t offset, std::size_t length) const override;
    std::uint64_t begin_write(std::uint64_t offset, std::size_t length) override;

    // A failed ring write, an RWF_DSYNC one above all, may have consumed the writeback error a later
    // fsync would report, so it fails every later flush as a failed fsync does.
    void end_write(std::uint64_t /*offset*/, bool ok) noexcept override
    {
        if (!ok)
        {
            flush_failed_.store(true);
            return;
        }
        // Sample *after* completion. A flush already started when this
        // write finished cannot certify it, even if it completes later.
        const auto mark = flush_mark();
        auto prior = dirty_mark_.load();
        while (prior < mark && !dirty_mark_.compare_exchange_weak(prior, mark))
        {
        }
    }

    std::uint64_t begin_flush() override;
    void end_flush(std::uint64_t token, bool ok) noexcept override;

    // Completed flushes (fsync calls) on this open file.
    std::uint64_t flush_count() const
    {
        return flushes_completed_.load();
    }

    // A position in the write stream. flushed_since(mark) becomes true once a flush
    // that started after the mark was taken has completed, and stays false after any
    // failed flush.
    std::uint64_t flush_mark() const
    {
        return flushes_started_.load();
    }

    bool flushed_since(std::uint64_t mark) const
    {
        return !flush_failed_.load() && newest_completed_.load() > mark;
    }

private:
    file_device(int fd, std::string identity, std::uint64_t size, bool writable);
    int fd_;
    std::string identity_;
    std::uint64_t size_;
    bool writable_;
    int owner_pid_;
    bool log_ = false;
    std::uint32_t alignment_ = 1, physical_ = 0;
    std::atomic<std::uint64_t> flushes_started_{0}, flushes_completed_{0}, newest_completed_{0};
    std::atomic<std::uint64_t> range_writes_{0};
    struct writeback_worker;
    std::unique_ptr<writeback_worker> worker_;
    std::mutex barrier_;
    std::atomic<std::uint64_t> dirty_mark_{0}, merged_{0};
    std::atomic<bool> flush_failed_{false};
    void check(std::uint64_t offset, std::size_t length) const;
};

std::string random_uuid();
} // namespace tau::shora
