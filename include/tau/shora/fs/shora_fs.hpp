#pragma once
#include <tau/shora/array/stripe_array.hpp>

#include <map>

namespace tau::shora
{
// RFC 0026. The owner serializes requests and keeps the array alive.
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
        std::uint64_t ino = 0, size = 0;
        std::string name;
        std::uint64_t parent = 1;
        bool directory = false;
        std::uint64_t allocated = 0;
    };

    static constexpr std::uint64_t root = 1;
    shora_fs(stripe_array& array, std::string volume, mode access, std::uint32_t metadata_pages = 0);
    ~shora_fs() = default;
    shora_fs(shora_fs&&) = delete;
    shora_fs& operator=(shora_fs&&) = delete;
    shora_fs(const shora_fs&) = delete;
    shora_fs& operator=(const shora_fs&) = delete;

    std::size_t entry_count() const
    {
        return nodes_.size();
    }

    bool writable() const
    {
        return writable_;
    }

    std::optional<file> stat(std::uint64_t ino) const;
    std::size_t extent_count(std::uint64_t ino) const;
    std::vector<file> list(std::uint64_t parent = root) const;
    std::optional<file> lookup(const std::string& name, std::uint64_t parent = root) const;
    file create(const std::string& name, std::uint64_t parent = root);
    file mkdir(const std::string& name, std::uint64_t parent = root);
    void rename(const std::string& from, const std::string& to, std::uint64_t parent = root, std::uint64_t dest = root);
    void unlink(const std::string& name, std::uint64_t parent = root);
    void rmdir(const std::string& name, std::uint64_t parent = root);
    void truncate(std::uint64_t ino, std::uint64_t size);

    void truncate_zero(std::uint64_t ino)
    {
        truncate(ino, 0);
    }

    byte_buffer read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const;
    void write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    void sync();

private:
    static constexpr std::uint32_t none = UINT32_MAX;
    static constexpr std::uint64_t page = 4096, run_bytes = 1_MiB;

    struct extent
    {
        std::uint64_t offset, length, lba, generation;
        std::uint32_t crc, slot = none;

        std::uint64_t end() const
        {
            return offset + length;
        }

        std::uint64_t physical() const
        {
            return (length + page - 1) / page * page;
        }
    };

    using runs = std::map<std::uint64_t, extent>;

    struct inode
    {
        file info;
        std::uint32_t slot = none;
        std::vector<std::uint32_t> names;
        runs data;
    };

    using key = std::pair<std::uint64_t, std::string>;
    using change = paged_index::index_change;

    struct append
    {
        std::uint64_t lba;
        std::span<const std::uint8_t> bytes;
    };

    // A transaction borrows free slots until publication. Retired slots are
    // unreachable in the new tree and may be used immediately via index CoW.
    struct edit
    {
        explicit edit(shora_fs& owner);
        shora_fs& fs;
        std::uint64_t next;
        std::uint32_t high, head;
        std::size_t remaining;
        std::vector<std::uint32_t> released;
        std::vector<change> changes;
        std::uint32_t allocate();
        void put(std::uint32_t slot, encoder e);
        void put_inode(const inode& item, std::uint32_t link, std::uint32_t first);
        void put_extent(std::uint64_t ino, const extent& run, std::uint32_t link);
        void put_name(inode& item);
        void publish(std::span<const append> plan = {});
    };

    stripe_array& array_;
    std::string volume_, index_;
    std::shared_ptr<void> lease_;
    bool writable_;
    std::uint32_t sectors_, limit_ = 0, high_ = 0, head_ = none;
    std::uint64_t transaction_ = 0, next_ = 2, zone_length_ = 0;
    std::size_t zone_count_ = 0, cursor_ = 0;
    std::vector<std::uint32_t> free_;
    std::map<std::uint64_t, inode> nodes_;
    std::map<key, std::uint64_t> names_;

    static bool valid_name(const std::string& name);
    static std::uint32_t first_run(const inode& item);
    std::uint32_t next_slot(std::uint64_t ino) const;
    void load();
    void load_legacy(decoder& d);
    void validate();
    void directory(std::uint64_t ino) const;
    file add(const std::string& name, std::uint64_t parent, bool is_dir);
    void remove(const std::string& name, std::uint64_t parent, bool is_dir);
    void detach(edit& tx, std::uint64_t ino, inode* moving);
    byte_buffer fetch(const extent& run) const;
    void replace(inode& item, std::uint64_t first, std::uint64_t end, std::uint64_t size, std::span<const append> plan);
};
} // namespace tau::shora
