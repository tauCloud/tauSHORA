#include <tau/shora/frontend/dispatch.hpp>
namespace tau::shora {
Response dispatch(Engine& engine, const Request& r) {
    auto s = engine.state(); auto it = s.volumes.find(r.volume);
    require(it != s.volumes.end(), Errc::invalid, "unknown frontend volume");
    const auto& v = it->second; auto factor = s.geometry.block_size / 512;
    require(r.sector % factor == 0 && r.sectors % factor == 0, Errc::invalid, "unaligned Linux sector request");
    auto lba = r.sector / factor; auto blocks = r.sectors / factor;
    auto zone = lba / s.geometry.zone_blocks;
    Response out;
    switch (r.op) {
    case Opcode::read: out.data = engine.read(r.volume, lba, blocks); break;
    case Opcode::write:
        require(r.data.size() == checked_mul(r.sectors, 512), Errc::invalid, "write buffer length mismatch");
        engine.write(r.volume, lba, r.data); break;
    case Opcode::append:
        require(lba % s.geometry.zone_blocks == 0 && zone < v.extents.size(), Errc::bounds, "append requires a zone start");
        require(r.data.size() == checked_mul(r.sectors, 512), Errc::invalid, "append buffer length mismatch");
        out.append_sector = engine.append(r.volume, static_cast<std::uint32_t>(zone), r.data) * factor; break;
    case Opcode::flush: engine.flush(); break;
    case Opcode::discard: engine.discard(r.volume, lba, blocks); break;
    case Opcode::write_zeroes: engine.write_zeroes(r.volume, lba, blocks); break;
    case Opcode::open: case Opcode::close: case Opcode::finish: case Opcode::reset: {
        require(lba % s.geometry.zone_blocks == 0 && zone < v.extents.size() && blocks == s.geometry.zone_blocks,
                Errc::bounds, "management request must cover exactly one zone");
        ZoneOp op = ZoneOp::open;
        if (r.op == Opcode::close) op = ZoneOp::close;
        if (r.op == Opcode::finish) op = ZoneOp::finish;
        if (r.op == Opcode::reset) op = ZoneOp::reset;
        engine.manage(r.volume, static_cast<std::uint32_t>(zone), op); break;
    }
    case Opcode::report:
        require(v.mode == VolumeMode::zoned && zone < v.extents.size(), Errc::bounds, "invalid zone report range");
        for (auto i = zone; i < v.extents.size(); ++i) {
            const auto& z = s.zones[v.extents[i]]; auto start = i * s.geometry.zone_blocks;
            out.zones.push_back({start * factor, s.geometry.zone_blocks * factor, s.geometry.capacity_blocks * factor,
                                (start + z.wp) * factor, z.state});
        }
        break;
    default: throw Error(Errc::unsupported, "unsupported block operation");
    }
    return out;
}
Response dispatch(NativeArray& array, const Request& r, const std::shared_ptr<void>& lease) {
    auto report = array.report_volume(r.volume); auto factor = array.block_size() / 512;
    require(r.sector % factor == 0 && r.sectors % factor == 0, Errc::invalid, "unaligned native Linux sector request");
    auto lba = r.sector / factor, length = report.front().length; auto blocks = r.sectors / factor;
    auto zone = lba / length; Response out;
    switch (r.op) {
        case Opcode::read: out.data = array.read_volume(r.volume, lba, blocks); break;
        case Opcode::write:
            require(r.data.size() == checked_mul(r.sectors, 512), Errc::invalid, "native write buffer length mismatch");
            array.write_volume(r.volume, lba, r.data, lease); break;
        case Opcode::append:
            require(lba % length == 0 && zone < report.size(), Errc::bounds, "native append requires a zone start");
            require(r.data.size() == checked_mul(r.sectors, 512), Errc::invalid, "native append buffer length mismatch");
            out.append_sector = checked_mul(array.append_volume(r.volume, static_cast<std::uint32_t>(zone), r.data, lease), factor); break;
        case Opcode::flush: array.flush(); break;
        case Opcode::open: case Opcode::close: case Opcode::finish: case Opcode::reset: {
            require(lba % length == 0 && zone < report.size() && blocks == length, Errc::bounds, "native management must cover exactly one zone");
            auto op = r.op == Opcode::open ? ZoneOp::open : r.op == Opcode::close ? ZoneOp::close :
                      r.op == Opcode::finish ? ZoneOp::finish : ZoneOp::reset;
            array.manage_volume(r.volume, static_cast<std::uint32_t>(zone), op, lease); break;
        }
        case Opcode::write_zeroes:
            require(checked_mul(r.sectors, 512) <= 1024 * 1024, Errc::bounds, "native zero write too large");
            array.write_volume(r.volume, lba, Bytes(static_cast<std::size_t>(checked_mul(r.sectors, 512))), lease); break;
        case Opcode::report:
            require(zone < report.size(), Errc::bounds, "invalid native report range");
            for (std::size_t i = zone; i < report.size(); ++i) {
                const auto& z = report[i];
                out.zones.push_back({checked_mul(z.start, factor), checked_mul(z.length, factor), checked_mul(z.capacity, factor),
                                     checked_mul(z.wp, factor), z.state});
            }
            break;
        default: throw Error(Errc::unsupported, "unsupported native block operation");
    }
    return out;
}
Response dispatch(NativePool& pool, const Request& r, const std::shared_ptr<void>& lease) {
    auto volumes = pool.volumes(); auto found = volumes.find(r.volume);
    require(found != volumes.end(), Errc::invalid, "unknown pool frontend volume");
    auto factor = pool.groups().at(found->second.extents.front().group).block_size / 512;
    auto report = pool.report_volume(r.volume);
    require(r.sector % factor == 0 && r.sectors % factor == 0, Errc::invalid, "unaligned pool Linux sector request");
    auto lba = r.sector / factor, length = report.front().length; auto blocks = r.sectors / factor;
    auto zone = lba / length; Response out;
    switch (r.op) {
        case Opcode::read: out.data = pool.read(r.volume, lba, blocks); break;
        case Opcode::write:
            require(r.data.size() == checked_mul(r.sectors, 512), Errc::invalid, "pool write buffer length mismatch");
            pool.write(r.volume, lba, r.data, lease); break;
        case Opcode::append:
            require(lba % length == 0 && zone < report.size(), Errc::bounds, "pool append requires a zone start");
            require(r.data.size() == checked_mul(r.sectors, 512), Errc::invalid, "pool append buffer length mismatch");
            out.append_sector = checked_mul(pool.append(r.volume, static_cast<std::uint32_t>(zone), r.data, lease), factor); break;
        case Opcode::flush: pool.flush(); break;
        case Opcode::open: case Opcode::close: case Opcode::finish: case Opcode::reset: {
            require(lba % length == 0 && zone < report.size() && blocks == length, Errc::bounds, "pool management must cover exactly one zone");
            auto op = r.op == Opcode::open ? ZoneOp::open : r.op == Opcode::close ? ZoneOp::close :
                      r.op == Opcode::finish ? ZoneOp::finish : ZoneOp::reset;
            pool.manage(r.volume, static_cast<std::uint32_t>(zone), op, lease); break;
        }
        case Opcode::write_zeroes:
            require(checked_mul(r.sectors, 512) <= 1024 * 1024, Errc::bounds, "pool zero write too large");
            pool.write(r.volume, lba, Bytes(static_cast<std::size_t>(checked_mul(r.sectors, 512))), lease); break;
        case Opcode::report:
            require(zone < report.size(), Errc::bounds, "invalid pool report range");
            for (std::size_t i = zone; i < report.size(); ++i) {
                const auto& z = report[i];
                out.zones.push_back({checked_mul(z.start, factor), checked_mul(z.length, factor), checked_mul(z.capacity, factor),
                                     checked_mul(z.wp, factor), z.state});
            }
            break;
        default: throw Error(Errc::unsupported, "unsupported pool block operation");
    }
    return out;
}
}
