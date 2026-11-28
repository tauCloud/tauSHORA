#include <tau/shora/frontend/dispatch.hpp>

namespace tau::shora
{
frontend_response dispatch(legacy_engine& engine, const frontend_request& r)
{
    auto s = engine.state();
    auto it = s.volumes.find(r.volume);
    require(it != s.volumes.end(), errc::invalid, "unknown frontend volume");
    const auto& v = it->second;
    auto factor = s.geometry.block_size / 512;
    require(r.sector % factor == 0 && r.sectors % factor == 0, errc::invalid, "unaligned Linux sector request");
    auto lba = r.sector / factor;
    auto blocks = r.sectors / factor;
    auto zone = lba / s.geometry.zone_blocks;
    frontend_response out;
    switch (r.op)
    {
        case opcode::read:
            out.data = engine.read(r.volume, lba, blocks);
            break;
        case opcode::write:
            require(r.data.size() == checked_mul(r.sectors, 512), errc::invalid, "write buffer length mismatch");
            engine.write(r.volume, lba, r.data);
            break;
        case opcode::append:
            require(
                lba % s.geometry.zone_blocks == 0 && zone < v.extents.size(),
                errc::bounds,
                "append requires a zone start"
            );
            require(r.data.size() == checked_mul(r.sectors, 512), errc::invalid, "append buffer length mismatch");
            out.append_sector = engine.append(r.volume, static_cast<std::uint32_t>(zone), r.data) * factor;
            break;
        case opcode::flush:
            engine.flush();
            break;
        case opcode::discard:
            engine.discard(r.volume, lba, blocks);
            break;
        case opcode::write_zeroes:
            engine.write_zeroes(r.volume, lba, blocks);
            break;
        case opcode::open:
        case opcode::close:
        case opcode::finish:
        case opcode::reset:
        {
            require(
                lba % s.geometry.zone_blocks == 0 && zone < v.extents.size() && blocks == s.geometry.zone_blocks,
                errc::bounds,
                "management request must cover exactly one zone"
            );
            zone_op op = zone_op::open;
            if (r.op == opcode::close)
            {
                op = zone_op::close;
            }
            if (r.op == opcode::finish)
            {
                op = zone_op::finish;
            }
            if (r.op == opcode::reset)
            {
                op = zone_op::reset;
            }
            engine.manage(r.volume, static_cast<std::uint32_t>(zone), op);
            break;
        }
        case opcode::report:
            require(v.mode == volume_mode::zoned && zone < v.extents.size(), errc::bounds, "invalid zone report range");
            for (auto i = zone; i < v.extents.size(); ++i)
            {
                const auto& z = s.zones[v.extents[i]];
                auto start = i * s.geometry.zone_blocks;
                out.zones.push_back(
                    {start * factor,
                     s.geometry.zone_blocks * factor,
                     s.geometry.capacity_blocks * factor,
                     (start + z.wp) * factor,
                     z.state}
                );
            }
            break;
        default:
            throw error(errc::unsupported, "unsupported block operation");
    }
    return out;
}

frontend_response dispatch(stripe_array& array, const frontend_request& r, const std::shared_ptr<void>& lease)
{
    auto report = array.report_volume(r.volume);
    auto factor = array.block_size() / 512;
    require(r.sector % factor == 0 && r.sectors % factor == 0, errc::invalid, "unaligned native Linux sector request");
    auto lba = r.sector / factor, length = report.front().length;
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
            array.write_volume(r.volume, lba, r.data, lease);
            break;
        case opcode::append:
            require(lba % length == 0 && zone < report.size(), errc::bounds, "native append requires a zone start");
            require(
                r.data.size() == checked_mul(r.sectors, 512),
                errc::invalid,
                "native append buffer length mismatch"
            );
            out.append_sector =
                checked_mul(array.append_volume(r.volume, static_cast<std::uint32_t>(zone), r.data, lease), factor);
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
            require(checked_mul(r.sectors, 512) <= 1024 * 1024, errc::bounds, "native zero write too large");
            array
                .write_volume(r.volume, lba, byte_buffer(static_cast<std::size_t>(checked_mul(r.sectors, 512))), lease);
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
    auto lba = r.sector / factor, length = report.front().length;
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
            pool.write(r.volume, lba, r.data, lease);
            break;
        case opcode::append:
            require(lba % length == 0 && zone < report.size(), errc::bounds, "pool append requires a zone start");
            require(r.data.size() == checked_mul(r.sectors, 512), errc::invalid, "pool append buffer length mismatch");
            out.append_sector =
                checked_mul(pool.append(r.volume, static_cast<std::uint32_t>(zone), r.data, lease), factor);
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
            require(checked_mul(r.sectors, 512) <= 1024 * 1024, errc::bounds, "pool zero write too large");
            pool.write(r.volume, lba, byte_buffer(static_cast<std::size_t>(checked_mul(r.sectors, 512))), lease);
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
