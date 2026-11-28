#pragma once
#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/legacy/engine.hpp>
#include <tau/shora/pool/pool.hpp>

namespace tau::shora
{
enum class opcode
{
    read,
    write,
    append,
    flush,
    open,
    close,
    finish,
    reset,
    discard,
    write_zeroes,
    report
};

struct frontend_request
{
    opcode op = opcode::read;
    std::string volume;
    std::uint64_t sector = 0; // Linux UAPI units: always 512 bytes.
    std::uint32_t sectors = 0;
    byte_buffer data;
};

struct zone_report
{
    std::uint64_t start_sector, length_sectors, capacity_sectors, wp_sector;
    zone_state state;
};

struct frontend_response
{
    byte_buffer data;
    std::uint64_t append_sector = 0;
    std::vector<zone_report> zones;
};

// Transport-independent block contract used by the optional VM ublk frontend.
frontend_response dispatch(legacy_engine& engine, const frontend_request& request);
frontend_response dispatch(
    stripe_array& array,
    const frontend_request& request,
    const std::shared_ptr<void>& lease = {}
);
frontend_response dispatch(
    storage_pool& pool,
    const frontend_request& request,
    const std::shared_ptr<void>& lease = {}
);
} // namespace tau::shora
