#include "write_log_format.hpp"

#include <tau/shora/base/byte_io.hpp>
#include "write_log_checksum.hpp"

#include <algorithm>
#include <cstring>
#include <future>

namespace tau::shora::write_log
{
namespace
{
// Keep one allocation on the thread that released the last reference.
// A read can outlive both the eviction and the preparing thread.
thread_local byte_buffer* spare_page = nullptr;

struct page_storage
{
    byte_buffer data;

    explicit page_storage(std::span<const std::uint8_t> source)
    {
        struct slot
        {
            byte_buffer bytes;

            slot() = default;
            slot(const slot&) = delete;
            slot& operator=(const slot&) = delete;

            ~slot()
            {
                spare_page = nullptr;
            }
        };

        thread_local slot cache;
        spare_page = &cache.bytes;
        data.swap(cache.bytes);
        data.assign(source.begin(), source.end());
    }

    page_storage(const page_storage&) = delete;
    page_storage& operator=(const page_storage&) = delete;

    ~page_storage()
    {
        if (spare_page)
        {
            data.swap(*spare_page);
        }
    }
};

std::shared_ptr<const byte_buffer> copy_page(std::span<const std::uint8_t> source)
{
    require(source.size() == block_bytes, errc::invalid, "expected a whole log page");
    auto storage = std::make_shared<page_storage>(source);
    const auto* data = &storage->data;
    return {std::move(storage), data};
}
} // namespace

prepared_page::prepared_page(std::span<const std::uint8_t> source, std::uint64_t ino, std::uint64_t at)
    : bytes(copy_page(source))
    , checksum(crc32c(*bytes))
    , inode(ino)
    , offset(at)
    , prefix(
          [&]
          {
              std::array<std::uint8_t, 24> result{};
              byte_writer out(result);
              require(
                  out.u32(static_cast<std::uint32_t>(item_type::page)) && out.u32(block_bytes + 36) && out.u64(ino)
                      && out.u64(at),
                  errc::bounds,
                  "page item header"
              );
              return result;
          }()
      )
{
}
} // namespace tau::shora::write_log

namespace tau::shora::write_log::format_v5
{
namespace
{
using bytes = std::span<const std::uint8_t>;
constexpr std::uint64_t head_magic = 0x31474f4c42575354;    // TSWBLOG1
constexpr std::uint64_t segment_magic = 0x3147455342575354; // TSWBSEG1
constexpr std::uint64_t pad_magic = 0x3144415042575354;     // TSWBPAD1
constexpr std::uint64_t frame_magic = 0x314e585442575354;   // TSWBTXN1
constexpr std::uint64_t end_magic = 0x31444e4542575354;     // TSWBEND1
constexpr std::uint32_t version = 5;
constexpr std::size_t half = block_bytes / 2;
constexpr std::size_t prefix_bytes = half - sector_bytes;
constexpr std::size_t header_bytes = 128, trailer_bytes = 52;

void put(encoder& e, bytes value)
{
    e.bytes.insert(e.bytes.end(), value.begin(), value.end());
}

digest read_digest(decoder& d)
{
    digest value;
    for (auto& b : value)
    {
        b = d.u8();
    }
    return value;
}

// Each checked structure ends with the CRC of its full size including a
// zero checksum word. This also covers every reserved and alignment byte.
byte_buffer seal(encoder e, std::size_t size)
{
    require(e.bytes.size() <= size - 4, errc::bounds, "log header too long");
    e.bytes.resize(size);
    auto sum = crc32c(e.bytes);
    e.bytes.resize(size - 4);
    e.u32(sum);
    return std::move(e.bytes);
}

bool intact(bytes block)
{
    decoder d{block.last(4)};
    return d.u32() == extend_crc32c(crc32c(block.first(block.size() - 4)), std::array<std::uint8_t, 4>{});
}

encoder immutable(const binding& config)
{
    encoder e;
    e.bytes.reserve(block_bytes);
    e.u64(head_magic);
    e.u32(version);
    e.u32(config.alignment);
    put(e, config.array);
    put(e, config.filesystem);
    put(e, config.log_set);
    put(e, config.epoch);
    put(e, config.geometry);
    e.u64(config.segments);
    e.u32(config.segment_bytes);
    e.u32(config.legs);
    e.string(config.volume);
    return e;
}

void put_anchor(encoder& e, const anchor& point)
{
    e.u64(point.lsn);
    e.u64(point.end);
    put(e, point.chain);
}

anchor read_anchor(decoder& d)
{
    return {d.u64(), d.u64(), read_digest(d)};
}

encoder common(const binding& config, const head& value, std::size_t size)
{
    auto e = immutable(config);
    if (size)
    {
        e.bytes.resize(size - sector_bytes);
    }
    e.u64(value.generation);
    put(e, value.previous);
    put_anchor(e, value.committed);
    put_anchor(e, value.floor);
    put(e, value.floor_header);
    return e;
}

void check_anchor(const binding& config, const anchor& point)
{
    if (point.lsn == 0)
    {
        require(point == genesis(config), errc::corrupt, "wrong log genesis");
        return;
    }
    auto within = point.end % config.segment_bytes;
    require(
        point.end > block_bytes && point.end % config.alignment == 0 && (!within || within > block_bytes)
            && point.lsn <= (point.end - block_bytes) / config.alignment
            && (point.end - 1) / config.segment_bytes < point.lsn,
        errc::corrupt,
        "invalid log anchor"
    );
}

byte_buffer segment_header(const binding& config, std::uint64_t segment, const anchor& previous)
{
    encoder e;
    e.u64(segment_magic);
    put(e, config.epoch);
    e.u64(segment);
    e.u64(segment % config.segments);
    e.u64(previous.lsn + 1);
    put(e, previous.chain);
    return seal(std::move(e), block_bytes);
}

byte_buffer padding(std::size_t length)
{
    encoder e;
    e.u64(pad_magic);
    e.u32(static_cast<std::uint32_t>(length));
    return seal(std::move(e), length);
}

std::uint64_t frame_size(const binding& config, std::uint64_t payload)
{
    const auto unit = config.alignment;
    return (header_bytes + payload + trailer_bytes + unit - 1) / unit * unit;
}

struct layout
{
    std::uint64_t payload, length, skip, position, end;
};

layout measure(const binding& config, std::uint64_t previous, std::span<const item> items)
{
    std::size_t payload = 0;
    for (const auto& value : items)
    {
        require(value.bytes.size() <= config.segment_bytes, errc::no_space, "log item too large");
        payload += 8 + value.bytes.size() + (value.type == item_type::page ? 36 : 0);
        require(
            frame_size(config, payload) <= config.segment_bytes - block_bytes,
            errc::no_space,
            "log frame too large"
        );
    }
    auto length = frame_size(config, payload);
    auto remaining = config.segment_bytes - previous % config.segment_bytes;
    auto skip = length > remaining ? remaining : 0;
    auto position = checked_add(previous, skip);
    bool starts_segment = position % config.segment_bytes == 0;
    if (starts_segment)
    {
        position = checked_add(position, block_bytes);
    }
    return {payload, length, skip, position, checked_add(position, length)};
}

struct frame_fields
{
    operation type;
    std::uint32_t payload, length, count;
};

std::array<std::uint8_t, header_bytes> frame_header(
    const binding& config,
    const anchor& previous,
    std::uint64_t position,
    const frame_fields& fields
)
{
    std::array<std::uint8_t, header_bytes> header{};
    byte_writer out(header);
    require(
        out.u64(frame_magic) && out.u32(version) && out.u32(static_cast<std::uint32_t>(fields.type)) && out.u32(0)
            && out.bytes(config.epoch) && out.u64(position / config.segment_bytes) && out.u64(position)
            && out.u64(previous.lsn + 1) && out.bytes(previous.chain) && out.u32(fields.payload)
            && out.u32(fields.length) && out.u32(fields.count) && out.zeros(out.remaining() - 4)
            && out.u32(crc32c(header)),
        errc::bounds,
        "log frame header"
    );
    return header;
}

void check_item(operation type, const item& value, std::uint64_t lsn, errc failure)
{
    if (value.type == item_type::metadata)
    {
        require(
            !value.bytes.empty() && !value.inode && !value.offset && !value.user_lsn && !value.dirty_since,
            failure,
            "invalid log metadata item"
        );
        return;
    }
    require(
        value.type == item_type::page && value.bytes.size() == block_bytes && value.inode != 0
            && value.offset % block_bytes == 0 && value.offset <= UINT64_MAX - block_bytes && value.user_lsn != 0
            && value.user_lsn <= lsn
            && (type == operation::write || type == operation::setattr || type == operation::carry),
        failure,
        "invalid log page item"
    );
}

// Encode each item header once. Only the chain sees a metadata CRC.
void put_item(encoder& frame, byte_writer& headers, const item& value)
{
    const auto start = headers.position();
    const auto* image = value.prepared;
    const bool page = value.type == item_type::page;
    const auto sum =
        image && page && image->bytes->data() == value.bytes.data() ? image->checksum : crc32c(value.bytes);
    // O_APPEND and retries can change the resolved file offset.
    if (page && image && image->inode == value.inode && image->offset == value.offset)
    {
        require(static_cast<bool>(headers.bytes(image->prefix)), errc::bounds, "log page prefix");
    }
    else
    {
        require(
            headers.u32(static_cast<std::uint32_t>(value.type))
                && headers.u32(static_cast<std::uint32_t>(value.bytes.size()) + (page ? 36 : 0))
                && (!page || (headers.u64(value.inode) && headers.u64(value.offset))),
            errc::bounds,
            "log item prefix"
        );
    }
    require(
        (!page || (headers.u64(value.user_lsn) && headers.u64(value.dirty_since))) && headers.u32(sum),
        errc::bounds,
        "log item fields"
    );
    put(frame, headers.written().subspan(start, page ? 44 : 8));
    put(frame, value.bytes);
}

std::vector<item> read_items(bytes body, const frame_fields& fields, const anchor& point, bytes header)
{
    decoder d{body};
    encoder headers;
    headers.bytes.reserve(std::size_t{44} * fields.count);
    std::vector<item> items;
    items.reserve(fields.count);
    for (std::size_t i = 0; i < fields.count; ++i)
    {
        auto start = d.pos;
        item value{static_cast<item_type>(d.u32()), {}};
        auto length = d.u32();
        require(length <= body.size() - d.pos, errc::corrupt, "truncated log item");
        auto payload = body.subspan(d.pos, length);
        d.pos += length;
        if (value.type == item_type::page)
        {
            decoder page{payload};
            value.inode = page.u64();
            value.offset = page.u64();
            value.user_lsn = page.u64();
            value.dirty_since = page.u64();
            value.checksum = page.u32();
            value.bytes = payload.subspan(page.pos);
            value.position = point.end - fields.length + header_bytes + d.pos - value.bytes.size();
            require(crc32c(value.bytes) == value.checksum, errc::corrupt, "log page checksum");
            put(headers, body.subspan(start, 8 + page.pos));
        }
        else
        {
            value.bytes = payload;
            put(headers, body.subspan(start, 8));
            headers.u32(crc32c(payload));
        }
        check_item(fields.type, value, point.lsn, errc::corrupt);
        items.push_back(value);
    }
    d.end();
    require(point.chain == checksum({header, headers.bytes}), errc::corrupt, "log chain mismatch");
    return items;
}

frame_fields parse_header(const binding& config, const anchor& previous, std::uint64_t position, bytes block)
{
    // Only the four variable fields come from the frame. Regenerate the
    // rest from the expected chain before using a length for another read.
    decoder d{block.first(header_bytes), 12};
    auto type = static_cast<operation>(d.u32());
    d.pos = 92;
    frame_fields fields{type, d.u32(), d.u32(), d.u32()};
    require(
        type >= operation::write && type <= operation::carry && fields.count > 0 && fields.count <= max_items
            && fields.count <= fields.payload / 8 && fields.length == frame_size(config, fields.payload)
            && fields.length <= config.segment_bytes - position % config.segment_bytes
            && std::ranges::equal(block.first(header_bytes), frame_header(config, previous, position, fields)),
        errc::corrupt,
        "invalid log transaction header"
    );
    return fields;
}

// Frame boundaries, predecessor links, padding and anchors are checked
// in order. For a long scan, overlap the item CRCs and chain check of one
// segment with reads and replay on the caller. A worker owns its bytes
// and never accesses a device, visitor or writer. A separate read
// may overlap the visitor only on devices supporting concurrent reads.
struct checked_frame
{
    anchor point;
    frame_fields fields;
    bytes data;
    std::vector<item> items{};

    void check()
    {
        items = read_items(data.subspan(header_bytes, fields.payload), fields, point, data.first(header_bytes));
    }
};

struct segment
{
    byte_buffer data{};
    std::vector<checked_frame> frames{};

    void check()
    {
        for (auto& frame : frames)
        {
            frame.check();
        }
    }
};

struct segment_reader
{
    const binding& config;
    const storage_device& device;
    std::uint64_t end, applied;
    const visitor& visit;
    bool parallel;
    segment current{};
    bytes remaining{};
    std::future<segment> pending{};
    std::future<byte_buffer> ahead{};

    void deliver(const checked_frame& frame) const
    {
        if (visit && frame.point.lsn > applied)
        {
            visit(frame.point, frame.fields.type, frame.items);
        }
    }

    void collect(std::future<segment> job) const
    {
        if (job.valid())
        {
            const auto verified = job.get();
            for (const auto& frame : verified.frames)
            {
                deliver(frame);
            }
        }
    }

    void submit()
    {
        if (!current.frames.empty())
        {
            auto older = std::move(pending);
            pending = std::async(
                std::launch::async,
                [batch = std::exchange(current, {})]() mutable
                {
                    batch.check();
                    return std::move(batch);
                }
            );
            collect(std::move(older));
        }
    }

    byte_buffer read(std::uint64_t position) const
    {
        const auto left = config.segment_bytes - position % config.segment_bytes;
        return read_exact(device, physical(config, position), std::min(left, end - position));
    }

    bytes peek(std::uint64_t position, std::size_t length)
    {
        require(length <= end - position, errc::corrupt, "log frame exceeds head");
        if (remaining.empty())
        {
            submit();
            current.data = ahead.valid() ? ahead.get() : read(position);
            remaining = current.data;
            const auto next = position + remaining.size();
            if (parallel && next < end && device.concurrent_reads())
            {
                ahead = std::async(std::launch::async, [this, next] { return read(next); });
            }
        }
        require(length <= remaining.size(), errc::corrupt, "log frame exceeds segment");
        return remaining.first(length);
    }

    void consume(std::size_t length)
    {
        remaining = remaining.subspan(length);
    }

    void verify(checked_frame frame)
    {
        if (parallel)
        {
            current.frames.push_back(std::move(frame));
        }
        else
        {
            frame.check();
            deliver(frame);
        }
    }
};

anchor read_frame(segment_reader& input, const anchor& previous, digest& header_hash)
{
    const auto& config = input.config;
    auto position = previous.end;
    std::size_t skip = 0;
    if (position % config.segment_bytes && decoder{input.peek(position, config.alignment)}.u64() == pad_magic)
    {
        skip = config.segment_bytes - position % config.segment_bytes;
        require(skip < input.end - position, errc::corrupt, "log padding reaches head");
        require(std::ranges::equal(input.peek(position, skip), padding(skip)), errc::corrupt, "log padding");
        input.consume(skip);
        position += skip;
    }
    if (position % config.segment_bytes == 0)
    {
        const auto block = input.peek(position, block_bytes);
        const auto segment = position / config.segment_bytes;
        require(
            std::ranges::equal(block, segment_header(config, segment, previous)),
            errc::corrupt,
            "log segment header"
        );
        header_hash = checksum({block});
        input.consume(block_bytes);
        position += block_bytes;
    }
    const auto fields = parse_header(config, previous, position, input.peek(position, config.alignment));
    require(fields.length > skip, errc::corrupt, "unnecessary log padding");
    const auto frame = input.peek(position, fields.length);
    input.consume(fields.length);
    position += fields.length;
    auto gap =
        frame.subspan(header_bytes + fields.payload, fields.length - trailer_bytes - header_bytes - fields.payload);
    static constexpr std::array<std::uint8_t, block_bytes> zeros{};
    decoder trailer{frame.last(trailer_bytes)};
    require(
        std::memcmp(gap.data(), zeros.data(), gap.size()) == 0 && trailer.u32() == fields.length
            && trailer.u64() == previous.lsn + 1 && trailer.u64() == end_magic,
        errc::corrupt,
        "invalid log body or trailer"
    );
    anchor point{previous.lsn + 1, position, read_digest(trailer)};
    input.verify({point, fields, frame});
    if (position % config.segment_bytes == 0)
    {
        header_hash = {};
    }
    return point;
}
} // namespace

anchor genesis(const binding& config)
{
    return {0, 0, checksum({immutable(config).bytes})};
}

digest common_digest(const binding& config, const head& value)
{
    return checksum({common(config, value, 0).bytes});
}

namespace
{
byte_buffer record(const binding& config, const head& value, std::uint32_t leg, std::uint32_t id)
{
    const auto size = config.alignment == sector_bytes ? half : block_bytes;
    auto e = common(config, value, size);
    e.bytes.resize(size - 28);
    e.u32(id);
    e.u32(leg);
    put(e, config.roster[leg].id);
    return seal(std::move(e), size);
}

// Compact banks contain two independent records. Put their mutable
// sectors side by side so one range FUA updates both CRCs and anchors.
byte_buffer unpack(bytes bank, unsigned copy)
{
    auto prefix = bank.subspan(copy * prefix_bytes, prefix_bytes);
    auto tail = bank.subspan(2 * prefix_bytes + std::size_t{copy} * sector_bytes, sector_bytes);
    byte_buffer result(prefix.begin(), prefix.end());
    result.insert(result.end(), tail.begin(), tail.end());
    return result;
}

std::optional<std::uint32_t> alignment(bytes data)
{
    if (!intact(data))
    {
        return {};
    }
    decoder d{data};
    require(d.u64() == head_magic, errc::corrupt, "wrong log head magic");
    require(d.u32() == version, errc::unsupported, "unsupported write log version");
    const auto unit = d.u32();
    require(
        unit == (data.size() == half ? sector_bytes : block_bytes),
        errc::unsupported,
        "unsupported log alignment for version"
    );
    return unit;
}
} // namespace

byte_buffer encode_head(const binding& config, const head& value, std::uint32_t leg, std::uint32_t bank)
{
    if (config.alignment == block_bytes)
    {
        return record(config, value, leg, bank);
    }
    byte_buffer result(block_bytes);
    for (unsigned copy : {0, 1})
    {
        const auto data = record(config, value, leg, 2 * bank + copy);
        std::copy_n(data.begin(), prefix_bytes, result.begin() + copy * prefix_bytes);
        std::copy_n(
            data.begin() + prefix_bytes,
            sector_bytes,
            result.begin() + 2 * prefix_bytes + std::size_t{copy} * sector_bytes
        );
    }
    return result;
}

std::optional<std::uint32_t> head_alignment(const byte_buffer& block)
{
    require(block.size() == block_bytes, errc::io, "short log head read");
    if (auto unit = alignment(unpack(block, 0)))
    {
        return unit;
    }
    return alignment(block);
}

std::optional<head> decode_head(
    const binding& config,
    const byte_buffer& block,
    std::uint32_t leg,
    std::uint32_t bank,
    unsigned copy
)
{
    const bool paired = config.alignment == sector_bytes;
    const auto data = paired ? unpack(block, copy) : block;
    if (!alignment(data))
    {
        return {};
    }
    decoder d{data, data.size() - sector_bytes};
    head result{d.u64(), read_digest(d), read_anchor(d), read_anchor(d), read_digest(d)};
    const auto id = paired ? 2 * bank + copy : bank;
    require(data == record(config, result, leg, id), errc::corrupt, "wrong log binding or head format");
    const auto& f = result.floor;
    const auto& last = result.committed;
    check_anchor(config, f);
    check_anchor(config, last);
    require(
        result.generation && result.generation - 1 <= last.lsn + f.lsn && (!f.lsn || result.generation >= 3)
            && (result.generation == 1) == (result.previous == digest{}) && (result.generation == 1) == (last.lsn == 0)
            && (f.end % config.segment_bytes == 0) == (result.floor_header == digest{}) && f.lsn <= last.lsn
            && f.end <= last.end
            && (last.end == f.end
                || (last.end - 1) / config.segment_bytes - f.end / config.segment_bytes < config.segments),
        errc::corrupt,
        "impossible log head"
    );
    return result;
}

std::uint64_t physical(const binding& config, std::uint64_t position)
{
    return 2 * block_bytes + position % (config.segments * config.segment_bytes);
}

byte_buffer read_exact(const storage_device& device, std::uint64_t offset, std::size_t length)
{
    auto data = device.read_range(offset, length);
    require(data.size() == length, errc::io, "short log read");
    return data;
}

std::uint64_t frame_end(const binding& config, std::uint64_t previous, std::span<const item> items)
{
    return measure(config, previous, items).end;
}

std::uint64_t first_page(const binding& config, std::uint64_t end, std::span<const item> items)
{
    const auto metadata = 8 + items.front().bytes.size();
    const auto payload = metadata + (items.size() - 1) * page_stride;
    return end - frame_size(config, payload) + header_bytes + metadata + (page_stride - block_bytes);
}

anchor encode(
    const binding& config,
    const head& durable,
    const anchor& previous,
    operation type,
    std::span<const item> items,
    std::vector<byte_buffer>& pending,
    frame_index& retained,
    byte_buffer& spare
)
{
    require(durable.generation < UINT64_MAX, errc::bounds, "log generation exhausted");
    auto lsn = checked_add(previous.lsn, 1);
    require(
        type >= operation::write && type <= operation::carry && !items.empty() && items.size() <= max_items,
        errc::invalid,
        "invalid log transaction"
    );
    for (const auto& value : items)
    {
        check_item(type, value, lsn, errc::invalid);
    }
    const auto [payload, length, skip, position, end] = measure(config, previous.end, items);
    const bool starts_segment = position % config.segment_bytes == block_bytes;
    // Charge the entire slot containing F. Even the tail PAD there is
    // part of the chain up to the first frame in the following segment.
    require(
        position / config.segment_bytes - durable.floor.end / config.segment_bytes < config.segments,
        errc::no_space,
        "log ring full"
    );
    require(end - durable.committed.end <= max_group_bytes, errc::resource, "commit the pending log group");

    byte_buffer pad;
    byte_buffer header;
    if (skip)
    {
        pad = padding(skip);
    }
    if (starts_segment)
    {
        header = segment_header(config, position / config.segment_bytes, previous);
    }
    frame_fields fields{
        type,
        static_cast<std::uint32_t>(payload),
        static_cast<std::uint32_t>(length),
        static_cast<std::uint32_t>(items.size())
    };
    const auto prefix = frame_header(config, previous, position, fields);
    std::array<std::uint8_t, 88> local{};
    byte_buffer large;
    if (items.size() > 2)
    {
        large.resize(44 * items.size());
    }
    byte_writer headers(large.empty() ? std::span<std::uint8_t>(local) : std::span<std::uint8_t>(large));

    // Adjacent small frames share the body transfer. Never
    // join across a segment. Reserve before borrowing the previous buffer.
    constexpr auto batch = 128_KiB;
    const bool join = !starts_segment && !pending.empty() && pending.back().size() + length <= batch;
    if (!join && pending.capacity() - pending.size() < 3)
    {
        pending.reserve(2 * pending.size() + 3);
    }
    encoder frame;
    if (join)
    {
        pending.back().reserve(std::min<std::size_t>(batch, config.segment_bytes - block_bytes));
        frame.bytes.swap(pending.back());
    }
    else
    {
        frame.bytes.swap(spare);
        frame.bytes.clear();
        frame.bytes.reserve(length);
    }
    const auto start = frame.bytes.size();
    try
    {
        put(frame, prefix);
        for (const auto& value : items)
        {
            put_item(frame, headers, value);
        }
        frame.bytes.resize(start + length);
        byte_writer trailer(std::span(frame.bytes).last(trailer_bytes));
        // The frame header includes its predecessor and absolute position.
        // Recovery regenerates any intervening PAD and segment header.
        const auto chain = checksum({prefix, headers.written()});
        require(
            trailer.u32(fields.length) && trailer.u64(lsn) && trailer.u64(end_magic) && trailer.bytes(chain),
            errc::bounds,
            "log frame trailer"
        );

        auto header_hash = retained.empty() ? durable.floor_header : retained.back().second;
        if (end % config.segment_bytes == 0)
        {
            header_hash = {};
        }
        else if (starts_segment)
        {
            header_hash = checksum({header});
        }
        retained.emplace_back(anchor{lsn, end, chain}, header_hash);
    }
    catch (...)
    {
        if (join)
        {
            frame.bytes.resize(start);
            pending.back().swap(frame.bytes);
        }
        throw;
    }
    if (join)
    {
        pending.back().swap(frame.bytes);
        return retained.back().first;
    }
    if (skip)
    {
        pending.push_back(std::move(pad));
    }
    if (starts_segment)
    {
        pending.push_back(std::move(header));
    }
    pending.push_back(std::move(frame.bytes));
    return retained.back().first;
}

void scan(
    const binding& config,
    const storage_device& device,
    const head& start,
    const head& selected,
    const recovery_points& points,
    const visitor& visit,
    frame_index* retained,
    std::optional<anchor> intermediate
)
{
    auto point = start.floor;
    auto header_hash = start.floor_header;
    if (auto offset = point.end % config.segment_bytes)
    {
        auto header = read_exact(device, physical(config, point.end - offset), block_bytes);
        require(intact(header) && checksum({header}) == header_hash, errc::corrupt, "wrong log floor segment");
    }

    const auto end = selected.committed.end;
    const bool parallel = end - point.end >= 32_MiB && config.segment_bytes >= 1_MiB;
    segment_reader input{config, device, end, points.applied.lsn, visit, parallel};
    for (;;)
    {
        // Check anchors at the point reached by parsing, never by seeking
        // to a position supplied in a head or by the caller.
        for (const auto& expected : {start.committed, selected.floor, points.applied, points.required})
        {
            if (point.lsn == expected.lsn)
            {
                require(point == expected, errc::corrupt, "log anchor mismatch");
            }
        }
        if (intermediate && point.lsn == intermediate->lsn)
        {
            require(point == *intermediate, errc::corrupt, "intermediate log anchor mismatch");
        }
        if (point == selected.floor)
        {
            require(header_hash == selected.floor_header, errc::corrupt, "log floor header mismatch");
        }
        if (retained && point.lsn > selected.floor.lsn)
        {
            retained->emplace_back(point, header_hash);
        }
        if (point.lsn == selected.committed.lsn)
        {
            require(point == selected.committed, errc::corrupt, "log does not reach committed head");
            input.submit();
            input.collect(std::move(input.pending));
            return;
        }
        point = read_frame(input, point, header_hash);
    }
}
} // namespace tau::shora::write_log::format_v5
