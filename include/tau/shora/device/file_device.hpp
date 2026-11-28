#pragma once
#include <tau/shora/device/device.hpp>

namespace tau::shora {
// A real persistent regular-file adapter. Physical block-device initialization
// is deliberately a separate adapter with its own geometry/scratch checks.
class FileDevice final : public Device {
public:
    static constexpr std::uint64_t header_size = 4096;
    static constexpr std::uint64_t data_offset = 2 * header_size;
    static std::shared_ptr<FileDevice> create(const std::string& path, std::uint64_t bytes);
    static std::shared_ptr<FileDevice> open(const std::string& path, bool writable = false);
    ~FileDevice() override;
    const std::string& identity() const override { return identity_; }
    std::uint64_t size() const override { return size_; }
    bool write_enabled() const override;
    Bytes read(std::uint64_t offset, std::size_t length) const override;
    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override;
    void flush() override;
private:
    FileDevice(int fd, std::string identity, std::uint64_t size, bool writable);
    int fd_;
    std::string identity_;
    std::uint64_t size_;
    bool writable_;
    int owner_pid_;
    void check(std::uint64_t offset, std::size_t length) const;
};
std::string random_uuid();
}
