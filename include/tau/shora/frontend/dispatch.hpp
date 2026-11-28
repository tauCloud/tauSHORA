#pragma once
#include <tau/shora/legacy/engine.hpp>
#include <tau/shora/raid/stripe_array.hpp>
#include <tau/shora/pool/pool.hpp>
namespace tau::shora {
enum class Opcode { read, write, append, flush, open, close, finish, reset, discard, write_zeroes, report };
struct Request {
    Opcode op = Opcode::read;
    std::string volume;
    std::uint64_t sector = 0; // Linux UAPI units: always 512 bytes.
    std::uint32_t sectors = 0;
    Bytes data;
};
struct ZoneReport {
    std::uint64_t start_sector, length_sectors, capacity_sectors, wp_sector;
    ZoneState state;
};
struct Response {
    Bytes data;
    std::uint64_t append_sector = 0;
    std::vector<ZoneReport> zones;
};
// Transport-independent block contract used by the optional VM ublk frontend.
Response dispatch(Engine& engine, const Request& request);
Response dispatch(NativeArray& array, const Request& request, const std::shared_ptr<void>& lease = {});
Response dispatch(NativePool& pool, const Request& request, const std::shared_ptr<void>& lease = {});
}
