#pragma once
#include <tau/shora/array/stripe_array.hpp>

#include <map>

namespace tau::shora
{
// RFC 0025. One root directory. The owner serializes calls and keeps the
// array alive. Only sync() acknowledges persistence, including renames.
class shora_fs
{
public:
    enum class mode
    {
        format,
        mount,
        check
    };

    struct file
    {
        std::uint64_t ino, size;
        std::string name;
    };

    static constexpr std::size_t max_files = 32, max_bytes = 1_MiB;
    shora_fs(stripe_array& array, std::string volume, mode access);
    ~shora_fs() = default;
    shora_fs(shora_fs&&) = delete;
    shora_fs& operator=(shora_fs&&) = delete;
    shora_fs(const shora_fs&) = delete;
    shora_fs& operator=(const shora_fs&) = delete;
    std::vector<file> list() const;
    std::optional<file> lookup(const std::string& name) const;
    file create(const std::string& name);
    void rename(const std::string& from, const std::string& to);
    void unlink(const std::string& name);
    void truncate_zero(std::uint64_t ino);
    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    void sync();

private:
    using change = paged_index::index_change;

    struct directory
    {
        std::uint64_t transaction = 0, next = 2;
        std::map<std::uint32_t, file> files;
    };

    stripe_array& array_;
    std::string volume_, index_;
    std::shared_ptr<void> lease_;
    bool writable_;
    directory root_;
    std::uint32_t sectors_;
    byte_buffer encode(const directory& dir) const;
    void load();
    std::uint32_t slot(std::uint64_t ino) const;
    byte_buffer block(std::uint32_t i, std::uint32_t number, std::uint64_t& address) const;
    std::vector<change> clear(std::uint32_t i) const;
    void publish(
        directory next,
        std::span<const change> changes = {},
        std::span<const std::uint8_t> data = {},
        std::uint64_t lba = 0
    );
};
} // namespace tau::shora
