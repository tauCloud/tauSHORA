#pragma once
#include <tau/shora/device/device.hpp>
#include <tau/shora/raid/layout.hpp>
#include <map>

namespace tau::shora {
// Experimental bounded CMR image store, not an SMR data-placement backend.
// Banks hold a replicated certificate and an erasure-coded preparation area.
// Small joined roots can instead carry the entire payload inside each certificate.
class Store {
public:
    static constexpr std::size_t page_size = 4096;
    static constexpr std::size_t bank_size = 256 * 1024;
    static constexpr std::size_t maintenance_page_size = 16 * 1024;
    static constexpr std::size_t maintenance_offset = 2 * bank_size;
    static constexpr std::size_t media_size = maintenance_offset + 2 * maintenance_page_size;
    static constexpr std::size_t max_payload = 192 * 1024;
    static Store create(std::vector<std::shared_ptr<Device>> devices, RaidConfig config, std::string pool);
    static Store assemble(std::vector<std::shared_ptr<Device>> devices, bool allow_writes = true);
    Store() = default;
    Store(Store&&) = default;
    Store& operator=(Store&&) = default;
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    void commit(std::span<const std::uint8_t> payload);
    const Bytes& payload() const { return payload_; }
    const std::string& incarnation() const { return incarnation_; }
    const std::string& pool() const { return pool_; }
    const RaidConfig& config() const { return config_; }
    std::uint64_t sequence() const { return sequence_; }
    bool writable() const;
    bool healthy() const { return healthy_; }
    std::uint64_t membership_epoch() const { return epoch_; }
    const std::vector<std::string>& members() const { return members_; }
    struct Maintenance {
        enum class Phase : std::uint8_t { invalidate, copy, publish };
        Phase phase = Phase::invalidate;
        std::uint32_t member = 0;
        std::uint64_t offset = 0;
        std::uint64_t version = 1;
        Bytes base_descriptor;
        Bytes next_descriptor;
        // Small, durable annotation appended atomically with roster enrollment.
        // Native rebuilding uses it to distinguish enrollment from completion.
        Bytes payload_suffix;
    };
    const std::optional<Maintenance>& maintenance() const { return maintenance_; }
    // A new device identity replaces a slot only after verified publication.
    void begin_replacement(const std::map<std::uint32_t, std::shared_ptr<Device>>& replacements,
                           std::span<const std::uint8_t> payload_suffix = {});
    void begin_repair();
    bool step_maintenance(std::size_t max_bytes = 64 * 1024);
    bool maintenance_writable() const;
    std::vector<std::string> proposed_members() const;
    bool knows_device(const std::string& id) const { return bool(find_device(id)); }
    // Reads durable records again, verifies checksums and parity. Does not repair.
    void scrub() const;
    // Reserved conventional area beyond checkpoint/maintenance banks. Native
    // logs use it under the same writer lease and member durability policy.
    std::uint64_t auxiliary_size() const;
    Bytes read_auxiliary(std::uint32_t member, std::uint64_t offset, std::size_t length) const;
    void write_auxiliary(std::uint64_t offset, std::span<const std::uint8_t> bytes);
    struct AuxiliaryPage { std::uint64_t offset; std::span<const std::uint8_t> bytes; };
    void write_verified_pages(std::span<const AuxiliaryPage> pages);
    void write_auxiliary_member(std::uint32_t member, std::uint64_t offset, std::span<const std::uint8_t> bytes);
private:
    friend class PagedIndex;
    friend class NativeArray;
    struct DependentWrites {
        std::function<void(std::size_t)> write;
        std::function<void(std::size_t)> verify;
    };
    bool shares_flush_domain(std::size_t slot, const Device& data) const;
    void commit(std::span<const std::uint8_t> payload, const DependentWrites* data);
    void publish_with_pages(std::span<const AuxiliaryPage> pages, const std::function<void()>& publish);
    std::vector<AuxiliaryPage> checkpoint_pages_;
    std::vector<std::shared_ptr<Device>> devices_;
    RaidConfig config_;
    std::string pool_;
    std::vector<std::string> members_;
    Bytes payload_;
    Bytes descriptor_;
    std::string incarnation_;
    std::uint64_t epoch_ = 0;
    std::uint64_t sequence_ = 0;
    bool healthy_ = false;
    bool allow_writes_ = true;
    bool poisoned_ = false;
    std::optional<Maintenance> maintenance_;
    std::map<std::string, std::shared_ptr<void>> writer_leases_;
    bool acquire_writers(const std::vector<std::string>& members);
    bool own_writers(const std::vector<std::string>& members) const;
    std::shared_ptr<Device> find_device(const std::string& id) const;
    std::vector<std::shared_ptr<Device>> current_devices() const;
    void persist_maintenance();
    void begin_maintenance(const std::map<std::uint32_t, std::shared_ptr<Device>>& replacements,
                           std::span<const std::uint8_t> payload_suffix = {});
    Bytes maintenance_payload() const;
};
}
