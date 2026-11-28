#include <tau/shora/device/device.hpp>
#include <algorithm>
#include <fstream>
#include <iterator>

namespace tau::shora {
std::optional<FaultPlan> Scheduler::next(const std::string& operation) {
    trace.push_back(operation); auto current = events++;
    if (plan && plan->event == current) return plan;
    return {};
}
MemoryDevice::MemoryDevice(std::shared_ptr<Media> m, std::shared_ptr<Scheduler> s)
    : media_(std::move(m)), scheduler_(std::move(s)) {}
const std::string& MemoryDevice::identity() const { return media_->identity; }
std::uint64_t MemoryDevice::size() const { return media_->bytes.size(); }
void MemoryDevice::check(std::uint64_t offset, std::size_t length) const {
    require(media_->online, Errc::unavailable, "member offline");
    require(offset <= size() && length <= size() - offset, Errc::bounds, "device range out of bounds");
}
Bytes MemoryDevice::read(std::uint64_t offset, std::size_t length) const {
    check(offset, length);
    Bytes out(media_->bytes.begin() + offset, media_->bytes.begin() + offset + length);
    for (const auto& p : pending_) {
        auto begin = std::max(offset, p.offset), end = std::min(offset + length, p.offset + p.bytes.size());
        if (begin < end) std::copy(p.bytes.begin() + (begin - p.offset), p.bytes.begin() + (end - p.offset), out.begin() + (begin - offset));
    }
    return out;
}
void MemoryDevice::write(std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    check(offset, bytes.size()); auto f = scheduler_->next(identity() + ":write:" + std::to_string(offset));
    if (f && f->fault == Fault::crash_before) throw PowerCut();
    if (f && f->fault == Fault::io_error) throw Error(Errc::io, "injected write error");
    pending_.push_back({offset, {bytes.begin(), bytes.end()}});
    if (f && (f->fault == Fault::torn || f->fault == Fault::dropped)) {
        persist_pending(pending_.size() - 1, f->fault == Fault::torn ? f->tear_bytes : 0);
        throw PowerCut();
    }
    if (f && f->fault == Fault::crash_after) throw PowerCut();
}
void MemoryDevice::persist_pending(std::size_t index, std::size_t prefix) {
    require(index < pending_.size(), Errc::bounds, "pending index out of bounds");
    const auto& p = pending_[index]; auto n = std::min(prefix, p.bytes.size());
    std::copy_n(p.bytes.begin(), n, media_->bytes.begin() + p.offset);
    pending_.erase(pending_.begin() + index);
}
void MemoryDevice::flush() {
    check(0, 0); auto f = scheduler_->next(identity() + ":flush");
    if (f && f->fault == Fault::crash_before) throw PowerCut();
    if (f && f->fault == Fault::io_error) throw Error(Errc::io, "injected flush error");
    if (f && (f->fault == Fault::torn || f->fault == Fault::dropped)) {
        if (!pending_.empty()) persist_pending(0, f->fault == Fault::torn ? f->tear_bytes : 0);
        throw PowerCut();
    }
    while (!pending_.empty()) persist_pending(0);
    if (f && f->fault == Fault::crash_after) throw PowerCut();
}
void MemoryDevice::power_cut() { pending_.clear(); }
void save_media(const Media& media, const std::string& path) {
    Encoder e; e.string(media.identity); e.blob(media.bytes); auto b = frame(e.bytes);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    out.close(); require(bool(out), Errc::io, "cannot save media image");
}
std::shared_ptr<Media> load_media(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    require(bool(in), Errc::io, "cannot open media image"); auto length = in.tellg();
    require(length >= 0 && length <= 1024 * 1024, Errc::corrupt, "media image too large");
    in.seekg(0); Bytes raw(static_cast<std::size_t>(length));
    in.read(reinterpret_cast<char*>(raw.data()), length); require(bool(in), Errc::io, "short media image");
    auto payload = unframe(raw); Decoder d{payload}; auto id = d.string(); auto bytes = d.blob(); d.end();
    auto result = std::make_shared<Media>(id, 0); result->bytes = std::move(bytes); return result;
}
}
