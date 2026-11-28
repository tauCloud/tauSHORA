#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/meta/checkpoint_store.hpp>
#include <algorithm>

namespace tau::shora {
namespace {
constexpr std::uint64_t page = 4096, label_bytes = 2 * page;
class MetadataSlice final : public Device {
    std::shared_ptr<FileDevice> file_;
    std::uint64_t size_;
    void check(std::uint64_t offset, std::size_t count) const {
        require(offset <= size_ && count <= size_ - offset, Errc::bounds, "conventional slice out of bounds");
    }
public:
    MetadataSlice(std::shared_ptr<FileDevice> file, std::uint64_t size) : file_(std::move(file)), size_(size) {}
    const std::string& identity() const override { return file_->identity(); }
    std::uint64_t size() const override { return size_; }
    bool write_enabled() const override { return file_->write_enabled(); }
    Bytes read(std::uint64_t offset, std::size_t length) const override { check(offset, length); return file_->read(label_bytes + offset, length); }
    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override { check(offset, bytes.size()); file_->write(label_bytes + offset, bytes); }
    void flush() override { file_->flush(); }
};
void validate_layout(const PhysicalGeometry& g, std::uint32_t count, std::uint64_t metadata_bytes) {
    g.validate(); require(count && count <= 65536, Errc::bounds, "invalid persistent zone count");
    require(metadata_bytes >= Store::media_size && metadata_bytes % page == 0 && metadata_bytes <= (1ULL << 30),
            Errc::bounds, "invalid conventional metadata reservation");
}
std::uint64_t data_start(std::uint32_t count, std::uint64_t metadata_bytes) {
    return checked_add(checked_add(label_bytes, metadata_bytes), checked_mul(count, 2 * page));
}
Bytes label(const FileDevice& file, const PhysicalGeometry& g, std::uint32_t count, std::uint64_t metadata_bytes) {
    Encoder e; e.string("tauSHORA-zoned-file"); e.u32(1); e.string(file.identity());
    e.u32(g.block_size); e.u64(g.zone_blocks); e.u64(g.capacity_blocks); e.u32(g.max_open); e.u32(g.max_active);
    e.u32(count); e.u64(metadata_bytes); e.u64(data_start(count, metadata_bytes));
    auto bytes = frame(e.bytes); bytes.resize(page); return bytes;
}
}
FileZonedDevice::FileZonedDevice(std::shared_ptr<FileDevice> file, PhysicalGeometry geometry,
                               std::uint32_t count, std::uint64_t metadata_bytes)
    : file_(std::move(file)), metadata_(std::make_shared<MetadataSlice>(file_, metadata_bytes)), geometry_(geometry),
      zones_(count), versions_(count), records_offset_(label_bytes + metadata_bytes),
      data_offset_(data_start(count, metadata_bytes)) {}
std::shared_ptr<FileZonedDevice> FileZonedDevice::create(const std::string& path, PhysicalGeometry g,
                                                      std::uint32_t count, std::uint64_t metadata_bytes) {
    validate_layout(g, count, metadata_bytes);
    auto size = checked_add(data_start(count, metadata_bytes), checked_mul(checked_mul(g.zone_blocks, g.block_size), count));
    auto file = FileDevice::create(path, size);
    auto result = std::shared_ptr<FileZonedDevice>(new FileZonedDevice(file, g, count, metadata_bytes));
    for (std::uint32_t i = 0; i < count; ++i) for (std::uint64_t version : {1, 2}) {
        auto offset = checked_add(result->records_offset_, checked_mul(2ULL * i + version % 2, page));
        file->write(offset, result->pointer_record(i, {}, version)); result->versions_[i] = version;
    }
    file->flush(); auto bytes = label(*file, g, count, metadata_bytes);
    file->write(0, bytes); file->flush(); file->write(page, bytes); file->flush(); return result;
}
std::shared_ptr<FileZonedDevice> FileZonedDevice::open(const std::string& path, bool writable) {
    auto file = FileDevice::open(path, writable); std::optional<Bytes> selected;
    for (std::uint64_t offset : {std::uint64_t(0), page}) {
        std::optional<Bytes> raw;
        try { raw = unframe(file->read(offset, page)); } catch (const Error&) {}
        if (!raw) continue;
        Decoder d{*raw}; require(d.string() == "tauSHORA-zoned-file" && d.u32() == 1, Errc::unsupported, "unsupported zoned file label");
        require(!selected || *selected == *raw, Errc::corrupt, "conflicting zoned file labels"); selected = std::move(raw);
    }
    require(selected.has_value(), Errc::corrupt, "both zoned file labels invalid");
    Decoder d{*selected}; (void)d.string(); (void)d.u32(); require(d.string() == file->identity(), Errc::corrupt, "zoned file identity mismatch");
    PhysicalGeometry g; g.block_size = d.u32(); g.zone_blocks = d.u64(); g.capacity_blocks = d.u64();
    g.max_open = d.u32(); g.max_active = d.u32(); auto count = d.u32(); auto metadata_bytes = d.u64();
    validate_layout(g, count, metadata_bytes);
    require(d.u64() == data_start(count, metadata_bytes), Errc::corrupt, "invalid zoned data offset"); d.end();
    auto result = std::shared_ptr<FileZonedDevice>(new FileZonedDevice(file, g, count, metadata_bytes));
    require(checked_add(result->data_offset_, result->size()) == file->size(), Errc::corrupt, "zoned file length mismatch");
    result->load_pointers(); return result;
}
std::uint64_t FileZonedDevice::size() const { return checked_mul(checked_mul(geometry_.zone_blocks, geometry_.block_size), zones_.size()); }
Bytes FileZonedDevice::pointer_record(std::uint32_t index, PhysicalZone next, std::uint64_t version) const {
    Encoder e; e.string("tauSHORA-zone-pointer"); e.string(identity()); e.u32(index); e.u64(version);
    e.u64(next.wp); e.u8(static_cast<std::uint8_t>(next.state)); auto bytes = frame(e.bytes); bytes.resize(page); return bytes;
}
void FileZonedDevice::load_pointers() {
    for (std::uint32_t index = 0; index < zones_.size(); ++index) {
        for (std::uint64_t slot = 0; slot < 2; ++slot) {
            try {
                auto raw = unframe(file_->read(records_offset_ + (2ULL * index + slot) * page, page)); Decoder d{raw};
                require(d.string() == "tauSHORA-zone-pointer" && d.string() == identity() && d.u32() == index, Errc::corrupt, "misdirected zone pointer");
                auto version = d.u64(); PhysicalZone next; next.wp = d.u64(); next.state = static_cast<ZoneState>(d.u8()); d.end();
                require(version && version % 2 == slot && next.state <= ZoneState::full && next.wp % geometry_.block_size == 0 &&
                        next.wp <= checked_mul(geometry_.capacity_blocks, geometry_.block_size) &&
                        (next.state != ZoneState::empty || next.wp == 0) &&
                        (next.state != ZoneState::full || next.wp == checked_mul(geometry_.capacity_blocks, geometry_.block_size)),
                        Errc::corrupt, "invalid persistent zone pointer");
                if (version > versions_[index]) { versions_[index] = version; zones_[index] = next; }
            } catch (const Error&) {}
        }
        require(versions_[index], Errc::corrupt, "both zone pointer copies invalid");
    }
}
void FileZonedDevice::publish(std::uint32_t index, PhysicalZone next) {
    auto version = checked_add(versions_[index], 1); auto offset = records_offset_ + (2ULL * index + version % 2) * page;
    file_->write(offset, pointer_record(index, next, version)); file_->flush();
    zones_[index] = next; versions_[index] = version;
}
void FileZonedDevice::check_limits(std::uint32_t index, PhysicalZone next) const {
    std::uint32_t open = 0, active = 0;
    for (std::uint32_t i = 0; i < zones_.size(); ++i) {
        auto state = i == index ? next.state : zones_[i].state;
        open += state == ZoneState::implicit_open || state == ZoneState::explicit_open;
        active += state == ZoneState::implicit_open || state == ZoneState::explicit_open || state == ZoneState::closed;
    }
    require(!geometry_.max_open || open <= geometry_.max_open, Errc::resource, "persistent physical open zone limit");
    require(!geometry_.max_active || active <= geometry_.max_active, Errc::resource, "persistent physical active zone limit");
}
Bytes FileZonedDevice::read(std::uint64_t offset, std::size_t length) const {
    require(offset <= size() && length <= size() - offset, Errc::bounds, "persistent zoned read out of bounds");
    return file_->read(data_offset_ + offset, length);
}
std::vector<PhysicalZone> FileZonedDevice::report_zones() const {
    require(!poisoned_, Errc::io, "persistent zoned device requires reopen"); return zones_;
}
void FileZonedDevice::write(std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    require(write_enabled(), Errc::read_only, "persistent zoned device is read-only");
    require(!bytes.empty() && offset % geometry_.block_size == 0 && bytes.size() % geometry_.block_size == 0,
            Errc::invalid, "unaligned persistent zoned write");
    require(offset < size() && bytes.size() <= size() - offset, Errc::bounds, "persistent zoned write out of bounds");
    auto zone_bytes = checked_mul(geometry_.zone_blocks, geometry_.block_size); auto index = static_cast<std::uint32_t>(offset / zone_bytes);
    auto relative = offset % zone_bytes, capacity = checked_mul(geometry_.capacity_blocks, geometry_.block_size); auto next = zones_[index];
    require(next.state != ZoneState::full && relative == next.wp, Errc::invalid, "persistent physical write pointer mismatch");
    require(relative <= capacity && bytes.size() <= capacity - relative, Errc::bounds, "persistent physical zone capacity exceeded");
    next.wp += bytes.size(); next.state = next.wp == capacity ? ZoneState::full :
        next.state == ZoneState::explicit_open ? ZoneState::explicit_open : ZoneState::implicit_open;
    check_limits(index, next);
    try { publish(index, next); file_->write(data_offset_ + offset, bytes); } catch (...) { poisoned_ = true; throw; }
}
void FileZonedDevice::flush() {
    require(write_enabled(), Errc::read_only, "persistent zoned device is read-only");
    try { file_->flush(); } catch (...) { poisoned_ = true; throw; }
}
void FileZonedDevice::manage_zone(std::uint32_t index, ZoneOp operation) {
    require(write_enabled(), Errc::read_only, "persistent zoned device is read-only");
    require(index < zones_.size(), Errc::bounds, "persistent zone index out of bounds"); auto next = zones_[index];
    switch (operation) {
        case ZoneOp::open: require(next.state != ZoneState::full, Errc::invalid, "cannot open full persistent zone"); next.state = ZoneState::explicit_open; break;
        case ZoneOp::close:
            if (next.state == ZoneState::implicit_open || next.state == ZoneState::explicit_open) next.state = next.wp ? ZoneState::closed : ZoneState::empty;
            break;
        case ZoneOp::finish: next.wp = checked_mul(geometry_.capacity_blocks, geometry_.block_size); next.state = ZoneState::full; break;
        case ZoneOp::reset: next = {}; break;
        default: throw Error(Errc::unsupported, "unsupported persistent zone operation");
    }
    check_limits(index, next);
    if (next.wp == zones_[index].wp && next.state == zones_[index].state) return;
    try {
        if (operation == ZoneOp::reset || operation == ZoneOp::finish) file_->flush();
        publish(index, next);
    } catch (...) { poisoned_ = true; throw; }
}
ZonedFileSet open_zoned_files(std::span<const std::string> paths, bool writable) {
    ZonedFileSet out;
    for (const auto& path : paths) {
        auto file = FileZonedDevice::open(path, writable); out.metadata.push_back(file->metadata()); out.data.push_back(std::move(file));
    }
    return out;
}
}
