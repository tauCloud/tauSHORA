#include <tau/shora/frontend/dispatch.hpp>

namespace tau::shora
{
frontend_response dispatch(stripe_array& array, const frontend_request& r, const std::shared_ptr<void>& lease)
{
    auto report = array.report_volume(r.volume);
    auto factor = array.block_size() / 512;
    require(r.sector % factor == 0 && r.sectors % factor == 0, errc::invalid, "unaligned native Linux sector request");
    auto lba = r.sector / factor;
    auto length = report.front().length;
    auto blocks = r.sectors / factor;
    auto zone = lba / length;
    frontend_response out;
    switch (r.op)
    {
        case opcode::read:
            out.data = array.read_volume(r.volume, lba, blocks);
            break;
        case opcode::write:
            require(r.data.size() == checked_mul(r.sectors, 512), errc::invalid, "native write buffer length mismatch");
            array.write_volume(r.volume, lba, r.data, lease, nullptr, default_stripe_verification, r.fua);
            break;
        case opcode::append:
            require(lba % length == 0 && zone < report.size(), errc::bounds, "native append requires a zone start");
            require(
                r.data.size() == checked_mul(r.sectors, 512),
                errc::invalid,
                "native append buffer length mismatch"
            );
            out.append_sector = checked_mul(
                array.append_volume(r.volume, static_cast<std::uint32_t>(zone), r.data, lease, r.fua),
                factor
            );
            break;
        case opcode::flush:
            array.flush();
            break;
        case opcode::open:
        case opcode::close:
        case opcode::finish:
        case opcode::reset:
        {
            require(
                lba % length == 0 && zone < report.size() && blocks == length,
                errc::bounds,
                "native management must cover exactly one zone"
            );
            auto op = r.op == opcode::open     ? zone_op::open
                      : r.op == opcode::close  ? zone_op::close
                      : r.op == opcode::finish ? zone_op::finish
                                               : zone_op::reset;
            array.manage_volume(r.volume, static_cast<std::uint32_t>(zone), op, lease);
            break;
        }
        case opcode::write_zeroes:
            require(checked_mul(r.sectors, 512) <= 1_MiB, errc::bounds, "native zero write too large");
            array.write_volume(
                r.volume,
                lba,
                byte_buffer(static_cast<std::size_t>(checked_mul(r.sectors, 512))),
                lease,
                nullptr,
                default_stripe_verification,
                r.fua
            );
            break;
        case opcode::report:
            require(zone < report.size(), errc::bounds, "invalid native report range");
            for (std::size_t i = zone; i < report.size(); ++i)
            {
                const auto& z = report[i];
                out.zones.push_back(
                    {checked_mul(z.start, factor),
                     checked_mul(z.length, factor),
                     checked_mul(z.capacity, factor),
                     checked_mul(z.wp, factor),
                     z.state}
                );
            }
            break;
        default:
            throw error(errc::unsupported, "unsupported native block operation");
    }
    return out;
}

frontend_response dispatch(storage_pool& pool, const frontend_request& r, const std::shared_ptr<void>& lease)
{
    auto volumes = pool.volumes();
    auto found = volumes.find(r.volume);
    require(found != volumes.end(), errc::invalid, "unknown pool frontend volume");
    auto factor = pool.groups().at(found->second.extents.front().group).block_size / 512;
    auto report = pool.report_volume(r.volume);
    require(r.sector % factor == 0 && r.sectors % factor == 0, errc::invalid, "unaligned pool Linux sector request");
    auto lba = r.sector / factor;
    auto length = report.front().length;
    auto blocks = r.sectors / factor;
    auto zone = lba / length;
    frontend_response out;
    switch (r.op)
    {
        case opcode::read:
            out.data = pool.read(r.volume, lba, blocks);
            break;
        case opcode::write:
            require(r.data.size() == checked_mul(r.sectors, 512), errc::invalid, "pool write buffer length mismatch");
            pool.write(r.volume, lba, r.data, lease, r.fua);
            break;
        case opcode::append:
            require(lba % length == 0 && zone < report.size(), errc::bounds, "pool append requires a zone start");
            require(r.data.size() == checked_mul(r.sectors, 512), errc::invalid, "pool append buffer length mismatch");
            out.append_sector =
                checked_mul(pool.append(r.volume, static_cast<std::uint32_t>(zone), r.data, lease, r.fua), factor);
            break;
        case opcode::flush:
            pool.flush();
            break;
        case opcode::open:
        case opcode::close:
        case opcode::finish:
        case opcode::reset:
        {
            require(
                lba % length == 0 && zone < report.size() && blocks == length,
                errc::bounds,
                "pool management must cover exactly one zone"
            );
            auto op = r.op == opcode::open     ? zone_op::open
                      : r.op == opcode::close  ? zone_op::close
                      : r.op == opcode::finish ? zone_op::finish
                                               : zone_op::reset;
            pool.manage(r.volume, static_cast<std::uint32_t>(zone), op, lease);
            break;
        }
        case opcode::write_zeroes:
            require(checked_mul(r.sectors, 512) <= 1_MiB, errc::bounds, "pool zero write too large");
            pool.write(r.volume, lba, byte_buffer(static_cast<std::size_t>(checked_mul(r.sectors, 512))), lease, r.fua);
            break;
        case opcode::report:
            require(zone < report.size(), errc::bounds, "invalid pool report range");
            for (std::size_t i = zone; i < report.size(); ++i)
            {
                const auto& z = report[i];
                out.zones.push_back(
                    {checked_mul(z.start, factor),
                     checked_mul(z.length, factor),
                     checked_mul(z.capacity, factor),
                     checked_mul(z.wp, factor),
                     z.state}
                );
            }
            break;
        default:
            throw error(errc::unsupported, "unsupported pool block operation");
    }
    return out;
}
} // namespace tau::shora
