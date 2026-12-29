// Integrated v9 recovery exercise. Only the metadata files and the final
// real stripe occupy disk. All earlier data units have a deterministic,
// independently addressable representation on the simulated members.
#include "../tests/support/dense_index.hpp"

#include <bit>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace tau::shora;
using namespace tau::shora::test;
namespace dense = test::dense_index;

namespace
{
using timer = std::chrono::steady_clock;
constexpr auto unit = dense::unit;
constexpr auto members = dense::layout.members;
constexpr std::uint64_t page = paged_index::page_size;
constexpr auto sector = hc620_geometry.block_size;
constexpr auto index_id = "native/checksums";

double elapsed(timer::time_point start)
{
    return std::chrono::duration<double>(timer::now() - start).count();
}

long peak_kib()
{
    rusage usage{};
    check(getrusage(RUSAGE_SELF, &usage) == 0, "getrusage failed");
    return usage.ru_maxrss;
}

// Each simulated member unit is a four-byte prefix followed by a single
// repeated fill byte. A five-byte description suffices for both data and
// parity. Keep the original RAID10 fixture byte-for-byte.
using pattern = std::array<std::uint8_t, 5>;
using row_patterns = std::array<pattern, members>;

void unit_bytes(std::span<std::uint8_t> out, const pattern& shard)
{
    std::ranges::copy(std::span(shard).first(4), out.begin());
    std::ranges::fill(out.subspan(4), shard.back());
}

struct layout_model
{
    raid_config config;
    unsigned lanes;
    bool rotate;
    std::uint64_t stripe, blocks;

    explicit layout_model(raid_layout layout)
        : config{layout, members}
        , lanes(config.data_members())
        , rotate(layout == raid_layout::raid5)
        , stripe(std::uint64_t{unit} * lanes)
        , blocks(stripe / sector)
    {
    }

    // RAID5 carries 768 MiB in each 1 GiB logical address range.
    // Its checksum key space skips the non-writable padding.
    std::uint64_t lba(std::uint64_t key, std::uint64_t per_zone = dense::stripes) const
    {
        return key / per_zone * std::bit_ceil(blocks * per_zone) + key % per_zone * blocks;
    }

    pattern data(std::uint32_t key, unsigned lane) const
    {
        const auto tag = config.layout == raid_layout::raid10 ? 2 * key + lane
                                                              : std::rotl(4 * key + lane, static_cast<int>(lane * 8));
        pattern p{};
        for (unsigned i = 0; i < 4; ++i)
        {
            p[i] = static_cast<std::uint8_t>(tag >> (8 * i));
        }
        p.back() = 0x5d;
        return p;
    }

    byte_buffer record(std::uint32_t key) const
    {
        byte_buffer logical(stripe);
        for (unsigned i = 0; i < lanes; ++i)
        {
            unit_bytes(std::span(logical).subspan(std::size_t{i} * unit, unit), data(key, i));
        }
        return logical;
    }

    // Independent of the production encoder. For four-disk RAID6 the
    // coefficients are 1 and 2. Reduce the shifted byte modulo 0x11d.
    row_patterns physical(std::uint32_t key) const
    {
        row_patterns out{};
        for (unsigned lane = 0; lane < lanes; ++lane)
        {
            out.at(lane) = data(key, lane);
        }
        if (config.layout == raid_layout::raid10)
        {
            out[2] = out[0];
            out[3] = out[1];
        }
        if (config.layout == raid_layout::raid6)
        {
            for (unsigned i = 0; i < out.front().size(); ++i)
            {
                const auto x = out[1][i];
                const auto twice = static_cast<std::uint8_t>((x << 1) ^ ((x & 128U) ? 0x11dU : 0U));
                out[2][i] = out[0][i] ^ x;
                out[3][i] = out[0][i] ^ twice;
            }
        }
        if (rotate)
        {
            for (unsigned i = 0; i < out.front().size(); ++i)
            {
                out[3][i] = out[0][i] ^ out[1][i] ^ out[2][i];
            }
            // Both 128-stripe calibration and 4096-stripe production
            // zones restart the four-position cycle at slot zero.
            std::rotate(out.rbegin(), out.rbegin() + key % members, out.rend());
        }
        return out;
    }
};

// No device, file or parent pathname arguments. Run from a scratch directory.
// file_device exclusively creates regular files and uses O_NOFOLLOW on reopen.
struct scratch
{
    std::string path = "./shora-v9-XXXXXX";
    layout_model model;
    std::uint32_t zones;
    std::uint32_t physical;
    std::uint64_t keys;

    scratch(std::uint32_t count, raid_layout layout)
        : model(layout)
        , zones(count)
        , physical(count + (count >= 1024 ? 4 : 1))
        , keys(count * dense::stripes)
    {
        const auto budget = members * (page * dense::dense_pages(keys) + 512_MiB);
        require(std::filesystem::space(".").available > budget, errc::no_space, "insufficient scratch space");
        check(mkdtemp(path.data()) != nullptr, "mkdtemp failed");
        std::cout << "layout=" << model.config.name() << " rotate=" << model.rotate << " zones=" << zones
                  << " physical=" << physical << " keys=" << keys << " logical_bytes=" << keys * model.stripe
                  << " address_bytes=" << model.lba(keys) * sector << " scratch_budget=" << budget << '\n'
                  << std::flush;
    }

    scratch(const scratch&) = delete;
    scratch& operator=(const scratch&) = delete;

    std::string file(unsigned i, bool data = false) const
    {
        return path + (data ? "/data-" : "/meta-") + std::to_string(i);
    }

    ~scratch()
    {
        for (unsigned i = 0; i < members; ++i)
        {
            unlink(file(i).c_str());
            unlink(file(i, true).c_str());
        }
        rmdir(path.c_str());
    }
};

template <typename Work>
void phase(const char* label, Work run)
{
    std::cout.flush();
    const auto pid = fork();
    check(pid >= 0, "fork failed");
    if (!pid)
    {
        try
        {
            const auto start = timer::now();
            std::cout << "phase=" << label << '\n' << std::flush;
            run();
            std::cout << "ok=" << label << " seconds=" << elapsed(start) << " peak_kib=" << peak_kib() << '\n'
                      << std::flush;
            std::_Exit(0);
        }
        catch (const std::exception& e)
        {
            std::cerr << label << " failed, " << e.what() << '\n' << std::flush;
            std::_Exit(1);
        }
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        check(errno == EINTR, "waitpid failed");
    }
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "benchmark phase failed");
}

// CRC32C differences on fixed-length messages compose with XOR. The fifth
// table column accounts for all the repeated bytes of a shard together.
struct codes
{
    std::array<std::array<std::uint32_t, 256>, 5> delta{};
    std::uint32_t zero;
    layout_model model;

    explicit codes(layout_model layout)
        : zero(crc32c(byte_buffer(unit)))
        , model(layout)
    {
        byte_buffer bytes(unit);
        for (unsigned i = 0; i < delta.size(); ++i)
        {
            for (unsigned b = 1; b < 256; ++b)
            {
                pattern shard{};
                shard[i] = static_cast<std::uint8_t>(b);
                unit_bytes(bytes, shard);
                delta[i][b] = crc32c(bytes) ^ zero;
            }
        }
    }

    paged_index::index_payload operator()(std::uint32_t key) const
    {
        paged_index::index_payload value{};
        const auto patterns = model.physical(key);
        for (unsigned slot = 0; slot < members; ++slot)
        {
            auto sum = zero;
            for (unsigned i = 0; i < delta.size(); ++i)
            {
                sum ^= delta[i][patterns[slot][i]];
            }
            for (unsigned i = 0; i < 4; ++i)
            {
                value[4 * slot + i] = static_cast<std::uint8_t>(sum >> (8 * i));
            }
        }
        return value;
    }

    // Compute the full production encoder output, then place it by slot.
    // Check the synthetic data and checksum in every physical position.
    std::vector<byte_buffer> reference(std::uint32_t key) const
    {
        auto shards = encode_shards(model.config, model.record(key));
        const auto patterns = model.physical(key);
        const auto crc = (*this)(key);
        decoder d{crc};
        std::vector<byte_buffer> out(members);
        byte_buffer bytes(unit);
        for (unsigned slot = 0; slot < members; ++slot)
        {
            const auto logical = model.rotate ? (slot + members - key % members) % members : slot;
            out[slot] = std::move(shards[logical]);
            unit_bytes(bytes, patterns[slot]);
            check(bytes == out[slot] && d.u32() == crc32c(out[slot]), "physical shard or CRC mismatch");
        }
        return out;
    }
};

// Independently compare the wire model with ordinary RAID writes. Each
// 128-stripe zone crosses a leaf boundary. Leave the last stripe free,
// cold open, then seal it exactly like the large fixture.
void calibrate(const layout_model& model)
{
    constexpr unsigned per_zone = 128;
    constexpr unsigned zones = 3;
    constexpr std::uint64_t capacity = unit * per_zone / sector;
    const auto blocks = model.blocks;
    v9_rig rig(model.config, zones + 1, 32_MiB, {sector, capacity, capacity, 0, 0});
    const codes expected(model);
    array_options opts;
    opts.format_version = 9;
    auto a = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, zones, unit, model.rotate, opts);
    a->create_volume("all", zones);
    for (unsigned key = 0; key < zones * per_zone; ++key)
    {
        if (key == zones * per_zone - 1)
        {
            a->checkpoint();
            a.reset();
            rig.restart();
            a = rig.open(true);
        }
        const auto z = key / per_zone;
        check(
            a->append_volume("all", z, model.record(key), {}, true) == model.lba(key, per_zone),
            "calibration append offset"
        );
        const auto r = a->report_volume_zone("all", z);
        check(
            !r.generation && r.wp == model.lba(key, per_zone) + blocks
                && (r.state == zone_state::full) == ((key + 1) % per_zone == 0),
            "calibration boundary"
        );
    }
    a.reset();
    rig.restart();
    a = rig.open(false);
    const auto bands = a->zone_bands();
    for (unsigned key = 0; key < zones * per_zone; ++key)
    {
        check(
            a->index_get(index_id, key) == expected(key)
                && a->read_volume("all", model.lba(key, per_zone), blocks) == model.record(key),
            "calibration checksum/data"
        );
        const auto shards = expected.reference(key);
        const auto offset = (std::uint64_t{bands[key / per_zone]} * per_zone + key % per_zone) * unit;
        for (unsigned i = 0; i < members; ++i)
        {
            check(rig.devices[i]->read(offset, unit) == shards[i], "production member placement");
        }
    }
    for (const auto& r : a->report_volume("all"))
    {
        check(
            r.state == zone_state::full && !r.generation && r.wp == r.start + model.lanes * capacity,
            "calibration full zone"
        );
    }
    std::cout << "native_reference_shards=" << zones * per_zone * members
              << " native_reference_keys=" << zones * per_zone << '\n'
              << std::flush;
}

array_options options()
{
    array_options o;
    o.format_version = 9;
    o.dirty_page_limit = 16384;
    o.journal_bytes = 128_MiB;
    o.stripe_cache_bytes = 0;
    return o;
}

// Logical zone z is assigned physical band N-1-z. The only non-synthetic
// data is the final stripe on band zero. A fresh file contains zeros there.
// Persist the actual production write and use its bytes on every cold open.
class generated final : public zoned_device
{
    std::string id_;
    unsigned member_;
    const scratch& f_;
    std::shared_ptr<file_device> last_;
    bool empty_, full_;
    static constexpr auto band_bytes = dense::stripes * unit;

public:
    bool bad_first_unit = false;
    mutable std::atomic<unsigned> injected{};

    generated(const scratch& f, unsigned member, std::string id, bool fresh, bool writable)
        : id_(std::move(id))
        , member_(member)
        , f_(f)
        , last_(
              fresh ? file_device::create(f.file(member, true), unit)
                    : file_device::open(f.file(member, true), writable)
          )
        , empty_(fresh)
        , full_(!last_->is_zero(0, unit))
    {
    }

    const std::string& identity() const override
    {
        return id_;
    }

    std::uint64_t size() const override
    {
        return f_.physical * band_bytes;
    }

    bool write_enabled() const override
    {
        return last_->write_enabled();
    }

    const physical_geometry& geometry() const override
    {
        return hc620_geometry;
    }

    physical_zone report_zone(std::uint32_t i) const override
    {
        require(i < f_.physical, errc::bounds, "invalid simulated band");
        if (empty_ || i >= f_.zones)
        {
            return {};
        }
        if (!i && !full_)
        {
            return {band_bytes - unit, zone_state::closed};
        }
        return {band_bytes, zone_state::full};
    }

    std::vector<physical_zone> report_zones() const override
    {
        std::vector<physical_zone> result(f_.physical);
        for (unsigned i = 0; i < f_.physical; ++i)
        {
            result[i] = report_zone(i);
        }
        return result;
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        require(
            offset < size() && length && length <= size() - offset && !(offset % unit) && !(length % unit),
            errc::bounds,
            "unexpected generated read"
        );
        byte_buffer bytes(length);
        for (std::size_t i = 0; i < length; i += unit)
        {
            const auto band = static_cast<std::uint32_t>((offset + i) / band_bytes);
            const auto within = (offset + i) % band_bytes;
            require(within + unit <= report_zone(band).wp, errc::bounds, "read past simulated WP");
            auto out = std::span(bytes).subspan(i, unit);
            if (!band && within + unit == band_bytes)
            {
                std::ranges::copy(last_->read(0, unit), out.begin());
            }
            else
            {
                const auto key = (f_.zones - 1 - band) * dense::stripes + within / unit;
                unit_bytes(out, f_.model.physical(key)[member_]);
                if (bad_first_unit && !key)
                {
                    out.back() ^= 0x40;
                    ++injected;
                }
            }
        }
        return bytes;
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> bytes) override
    {
        require(
            !empty_ && !full_ && offset == band_bytes - unit && bytes.size() == unit,
            errc::bounds,
            "unexpected data write"
        );
        last_->write(0, bytes);
        full_ = true;
    }

    void flush() override
    {
        last_->flush();
    }

    void manage_zone(std::uint32_t, zone_op) override
    {
        throw error(errc::invalid, "unexpected zone command");
    }
};

// Changes are restricted to this fixture's shape. Start from production
// create_volume output. Retain each unchanged page, authenticate modified
// pages in alternate slots, then use the public certificate store.
struct seed_map
{
    struct ref
    {
        std::uint64_t generation;
        std::uint32_t slot, crc;
    };

    static constexpr std::size_t chunk = 4000;
    static constexpr std::size_t row = 37;
    byte_buffer image;
    std::vector<ref> refs;
    std::uint64_t offset, arena;
    std::size_t rows, root_pos, epoch_pos;
    std::uint32_t physical, zones, dirty;
    byte_buffer root;

    explicit seed_map(const checkpoint_store& store)
    {
        decoder d{store.payload()};
        check(d.string() == "tauSHORA-native" && d.u32() == 9 && d.u32() == 1, "unexpected v9 directory");
        physical = d.u32();
        offset = d.u64();
        check(d.u64() == store.membership_epoch(), "map membership");
        const auto size = d.u32();
        const auto count = d.u32();
        check(count == (size + chunk - 1) / chunk, "map length");
        for (unsigned i = 0; i < count; ++i)
        {
            const auto& r = refs.emplace_back(ref{d.u64(), d.u32(), d.u32()});
            const auto bytes = store.read_auxiliary(0, offset + page * r.slot, page);
            decoder h{bytes};
            check(
                crc32c(bytes) == r.crc && h.string() == "tauSHORA-native-page" && h.u32() == 1
                    && h.string() == store.incarnation() && h.u64() == r.generation && h.u64() == offset && h.u32() == i
                    && h.u32() == r.slot && r.slot / 2 == i,
                "map page header"
            );
            const auto n = h.u32();
            check(h.pos == page - chunk && n == std::min(size - i * chunk, chunk), "map page size");
            image.insert(image.end(), bytes.begin() + h.pos, bytes.begin() + h.pos + n);
        }
        d.end();
        decoder m{image};
        check(m.string() == "tauSHORA-native" && m.u32() == 9, "map magic");
        check(static_cast<bool>(m.u32() & 2U) == (store.config().layout == raid_layout::raid5), "rotation flag");
        check(
            m.u32() == sector && m.u64() == hc620_geometry.zone_blocks && m.u64() == hc620_geometry.capacity_blocks
                && !m.u32() && !m.u32() && m.u32() == physical && m.u32() == unit,
            "native geometry"
        );
        zones = m.u32();
        rows = m.pos;
        check(m.pos + row * zones < image.size(), "zone rows");
        m.pos += row * zones;
        check(m.u32() == 1 && m.string() == "all" && m.u32() == zones, "volume count");
        for (unsigned z = 0; z < zones; ++z)
        {
            check(m.u32() == z, "volume owner");
        }
        check(m.u32() == 1 && m.string() == index_id && m.string().empty(), "checksum owner");
        arena = m.u64();
        (void)m.u32();
        root_pos = m.pos + 4;
        root = m.blob();
        check(m.string() == "tauSHORA-journal" && m.u32() == 1, "journal descriptor");
        const auto journal_start = m.u64();
        check(journal_start + m.u64() == offset && m.u8() == 1 + store.config().parity(), "journal ring");
        epoch_pos = m.pos;
        check(m.u64() == store.sequence(), "journal sequence");
        (void)m.u64();
        check(m.u64() == store.membership_epoch(), "journal membership");
        (void)m.u32();
        dirty = m.u32();
        for (unsigned i = 0; i < 3; ++i)
        {
            (void)m.u32();
        }
        m.end();
    }

    std::uint64_t root_page() const
    {
        decoder d{root};
        check(d.string() == "tauSHORA-paged-index" && d.u32() == 2 && root.size() >= 16, "index descriptor");
        d.pos = root.size() - 16;
        const auto slot = d.u32();
        check(slot != UINT32_MAX, "missing index page");
        return arena + std::uint64_t{slot} * page;
    }

    void commit(checkpoint_store& store, std::span<const std::uint8_t> next, std::uint64_t first, std::uint64_t end)
    {
        check(root.size() == next.size() && first < end && !(first % dense::stripes), "unexpected checkpoint interval");
        const auto sequence = store.sequence() + 1;
        auto before = image;
        std::ranges::copy(next, image.begin() + root_pos);
        encoder epoch;
        epoch.u64(sequence);
        std::ranges::copy(epoch.bytes, image.begin() + epoch_pos);
        for (auto k = first; k < end; k += dense::stripes)
        {
            const auto z = k / dense::stripes;
            const auto n = std::min(end - k, dense::stripes);
            const auto pos = rows + z * row;
            decoder empty{image, pos};
            check(!empty.u64() && !empty.u8() && empty.u32() == UINT32_MAX && !empty.u32(), "zone not empty");
            encoder changed;
            changed.u8(static_cast<std::uint8_t>(n == dense::stripes ? zone_state::full : zone_state::closed));
            changed.u32(zones - 1 - z);
            changed.u32(n);
            std::ranges::copy(changed.bytes, std::span(image).subspan(pos + 8).begin());
        }
        encoder out;
        out.string("tauSHORA-native");
        out.u32(9);
        out.u32(1);
        out.u32(physical);
        out.u64(offset);
        out.u64(store.membership_epoch());
        out.u32(image.size());
        out.u32(refs.size());
        std::vector<byte_buffer> payloads;
        std::vector<checkpoint_store::auxiliary_page> pages;
        for (unsigned i = 0; i < refs.size(); ++i)
        {
            auto& r = refs[i];
            const auto body =
                std::span(image).subspan(i * chunk, std::min<std::size_t>(chunk, image.size() - i * chunk));
            if (!std::ranges::equal(body, std::span(before).subspan(i * chunk, body.size())))
            {
                r.generation = sequence;
                r.slot ^= 1;
                encoder h;
                h.string("tauSHORA-native-page");
                h.u32(1);
                h.string(store.incarnation());
                h.u64(sequence);
                h.u64(offset);
                h.u32(i);
                h.u32(r.slot);
                h.u32(body.size());
                check(h.bytes.size() == page - chunk, "wrong page header size");
                h.bytes.insert(h.bytes.end(), body.begin(), body.end());
                h.bytes.resize(page);
                r.crc = crc32c(h.bytes);
                auto& bytes = payloads.emplace_back(std::move(h.bytes));
                pages.push_back({offset + page * r.slot, bytes});
            }
            out.u64(r.generation);
            out.u32(r.slot);
            out.u32(r.crc);
        }
        store.write_verified_pages(pages);
        store.commit(out.bytes);
    }
};

using metadata = std::vector<std::shared_ptr<storage_device>>;
using devices = std::vector<std::shared_ptr<zoned_device>>;

void build(const scratch& f)
{
    metadata files;
    devices disks;
    const auto begin = timer::now();
    for (unsigned i = 0; i < members; ++i)
    {
        auto& file = files.emplace_back(file_device::create(f.file(i), hc620_cmr));
        disks.push_back(std::make_shared<generated>(f, i, file->identity(), true, true));
    }
    {
        stripe_array a(
            checkpoint_store::create(files, f.model.config, "dense-v9"),
            std::move(disks),
            f.zones,
            unit,
            f.model.rotate,
            options()
        );
        a.create_volume("all", f.zones);
    }
    auto store = checkpoint_store::assemble(files, true);
    seed_map image(store);
    paged_index tree(
        store,
        image.arena,
        image.root,
        [](const byte_buffer&) { throw std::runtime_error("unexpected direct publication"); }
    );
    check(tree.key_limit() == f.keys && tree.stats().entries == 0, "unexpected key domain");
    tree.set_publication(index_publication::deferred, image.dirty);
    std::cout << "arena_pages=" << tree.stats().total_pages << " dirty_limit=" << image.dirty
              << " map_pages=" << image.refs.size() << '\n'
              << std::flush;
    const codes checksum(f.model);
    std::uint64_t done = 0;
    std::uint64_t first = 0;
    unsigned checkpoints = 0;
    std::vector<paged_index::index_change> batch(dense::stripes);
    const auto last = f.keys - 1;
    while (done < last)
    {
        batch.resize(std::min(dense::stripes, last - done));
        for (auto& c : batch)
        {
            c = {done, checksum(done)};
            ++done;
        }
        tree.apply_deferred(batch);
        if (done != last && !tree.checkpoint_due() && tree.dirty_pages() + 64 + tree.stats().height <= image.dirty)
        {
            continue;
        }
        auto capture = value_or_throw(tree.capture(store.sequence() + 1));
        std::ranges::sort(capture.pages, {}, &checkpoint_store::auxiliary_page::offset);
        std::vector<byte_buffer> chunks;
        std::vector<checkpoint_store::auxiliary_page> runs;
        for (const auto& p : capture.pages)
        {
            if (runs.empty() || p.offset != runs.back().offset + chunks.back().size() || chunks.back().size() == 1_MiB)
            {
                runs.push_back({p.offset, {}});
                chunks.emplace_back();
            }
            auto& bytes = chunks.back();
            bytes.insert(bytes.end(), p.bytes.begin(), p.bytes.end());
            runs.back().bytes = bytes;
        }
        store.write_verified_pages(runs);
        image.commit(store, capture.root, first, done);
        tree.checkpoint_durable(capture);
        first = done;
        ++checkpoints;
        if (checkpoints == 1 || checkpoints % 16 == 0 || done == last)
        {
            std::cout << "checkpoint=" << checkpoints << " entries=" << done << " elapsed_s=" << elapsed(begin)
                      << " peak_kib=" << peak_kib() << '\n'
                      << std::flush;
        }
    }
    check(tree.stats().entries == last && !tree.get(last), "seed key coverage");
}

enum class scenario
{
    seal,
    torn,
    bad_map,
    bad_index,
    degraded,
    fold,
    cold
};

// Only the targeted opening sees corruption. A cut, in contrast, writes
// a durable 512-byte prefix into a production recovery checkpoint.
struct injection
{
    scenario mode;
    std::uint64_t map = 0, index = 0;
    unsigned map_hits = 0, index_hits = 0;
    bool cut = false;
};

class faulty final : public storage_device
{
    std::shared_ptr<file_device> file_;
    unsigned member_;
    injection& inj_;

public:
    faulty(std::shared_ptr<file_device> f, unsigned member, injection& inj)
        : file_(std::move(f))
        , member_(member)
        , inj_(inj)
    {
    }

    const std::string& identity() const override
    {
        return file_->identity();
    }

    std::uint64_t size() const override
    {
        return file_->size();
    }

    bool write_enabled() const override
    {
        return file_->write_enabled();
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        auto result = file_->read(offset, length);
        const auto corrupt = [&](std::uint64_t at, unsigned& hits)
        {
            if (at && offset <= at && at - offset < length)
            {
                result[at - offset] ^= 1;
                ++hits;
            }
        };
        const bool single = inj_.mode == scenario::degraded && !member_;
        if (single || inj_.mode == scenario::bad_map)
        {
            corrupt(inj_.map, inj_.map_hits);
        }
        if (single || inj_.mode == scenario::bad_index)
        {
            corrupt(inj_.index, inj_.index_hits);
        }
        return result;
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        if (inj_.mode == scenario::torn && !member_ && offset >= checkpoint_store::media_size)
        {
            check(!inj_.cut && data.size() >= page, "unexpected checkpoint tear");
            file_->write_durable(offset, data.first(512));
            inj_.cut = true;
            std::cout << "cut_at=" << offset << " prefix=512 request=" << data.size() << '\n' << std::flush;
            throw error(errc::io, "interrupted recovery checkpoint");
        }
        file_->write(offset, data);
    }

    void flush() override
    {
        file_->flush();
    }
};

void verify(stripe_array& a, const scratch& f)
{
    const auto blocks = f.model.blocks;
    check(!a.journal_loss(), "journal loss");
    const auto stats = require_value(a.checksum_stats(), errc::corrupt, "missing checksum index");
    check(
        a.index_limit(index_id) == f.keys && stats.entries == f.keys && stats.used_pages == dense::dense_pages(f.keys),
        "full checksum coverage"
    );
    const auto reports = a.report_volume("all");
    const auto bands = a.zone_bands();
    check(reports.size() == f.zones && bands.size() == f.zones, "volume ownership");
    for (unsigned z = 0; z < f.zones; ++z)
    {
        const auto& r = reports[z];
        const auto capacity = dense::stripes * blocks;
        const auto length = std::bit_ceil(capacity);
        check(
            r.start == z * length && r.length == length && r.capacity == capacity && r.wp == r.start + capacity
                && r.state == zone_state::full && !r.generation && bands[z] == f.zones - 1 - z,
            "zone map mismatch"
        );
    }
    const codes expected(f.model);
    unsigned samples = 0;
    const auto probe = [&](std::uint64_t key)
    {
        const auto bytes = f.model.record(key);
        const auto crc = expected(key);
        (void)expected.reference(key);
        check(a.index_get(index_id, key) == crc, "checksum mismatch");
        check(a.read_volume("all", f.model.lba(key), blocks) == bytes, "read sample mismatch");
        ++samples;
    };
    for (unsigned i : {0U, 1U, 63U, 64U, 4094U, 4095U})
    {
        probe(i);
        probe(f.keys - 1 - i);
    }
    std::mt19937_64 random(47011); // NOLINT(bugprone-random-generator-seed) Fixed probes.
    for (unsigned i = 0; i < 256; ++i)
    {
        probe(random() % f.keys);
    }
    if (f.zones <= 64)
    {
        for (std::uint64_t i = 0; i < f.keys; ++i)
        {
            check(a.index_get(index_id, i) == expected(i), "dense key mismatch");
        }
    }
    std::cout << "owners=" << reports.size() << " entries=" << stats.entries << " used=" << stats.used_pages
              << " read_pages=" << stats.reads << " verified_stripes=" << samples
              << " exhaustive_keys=" << (f.zones <= 64 ? f.keys : 0) << '\n'
              << std::flush;
}

// At stripe zero, data occupy the first slots even under RAID5 rotation.
// Lose the two copies of one RAID10 lane, or parity()+1 other members.
unsigned failed_slot(const layout_model& model, unsigned index)
{
    return model.config.layout == raid_layout::raid10 ? 2 * index : index;
}

void reject_missing(const scratch& f)
{
    const auto count = f.model.config.parity() + 1;
    metadata files;
    for (unsigned i = 0; i < members; ++i)
    {
        bool omit = false;
        for (unsigned j = 0; j < count; ++j)
        {
            omit |= i == failed_slot(f.model, j);
        }
        if (!omit)
        {
            files.push_back(file_device::open(f.file(i)));
        }
    }
    try
    {
        (void)checkpoint_store::assemble(files, false);
    }
    catch (const error& e)
    {
        check(e.code == errc::unavailable, "wrong error for missing members");
        std::cout << "missing=" << count << " assembly=rejected\n" << std::flush;
        return;
    }
    throw std::runtime_error("assembled beyond tolerated member loss");
}

void data_faults(stripe_array& a, const scratch& f, const std::vector<std::shared_ptr<generated>>& sources)
{
    const auto blocks = f.model.blocks;
    const auto budget = f.model.config.parity();
    const auto final = codes(f.model).reference(f.keys - 1);
    for (unsigned i = 0; i < members; ++i)
    {
        check(sources[i]->read((dense::stripes - 1) * unit, unit) == final[i], "wrong persisted final shard");
    }
    for (unsigned j = 0; j < budget; ++j)
    {
        const auto slot = failed_slot(f.model, j);
        sources[slot]->bad_first_unit = true;
        const auto before = a.read_stats().degraded;
        check(
            a.read_volume("all", 0, blocks) == f.model.record(0) && sources[slot]->injected
                && a.read_stats().degraded > before,
            "data reconstruction failed"
        );
    }
    const auto fatal = failed_slot(f.model, budget);
    sources[fatal]->bad_first_unit = true;
    bool refused = false;
    try
    {
        (void)a.read_volume("all", 0, blocks);
    }
    catch (const error& e)
    {
        refused = e.code == errc::unavailable || e.code == errc::corrupt;
    }
    check(refused && sources[fatal]->injected, "excess data corruption accepted");
    for (const auto& source : sources)
    {
        source->bad_first_unit = false;
    }
    std::cout << "verified_final_shards=" << members << " recovered_bad_data=" << budget
              << " rejected_bad_data=" << budget + 1 << '\n'
              << std::flush;
}

void open_phase(const scratch& f, scenario mode)
{
    const bool writable = mode == scenario::seal || mode == scenario::torn || mode == scenario::fold;
    const bool degraded = mode == scenario::degraded;
    const auto missing = degraded ? f.model.config.parity() : 0U;
    const bool reject = mode == scenario::bad_index || mode == scenario::bad_map || mode == scenario::torn;
    injection inj{mode};
    std::vector<std::shared_ptr<generated>> sources;
    metadata files;
    devices disks;
    for (unsigned i = 0; i < members; ++i)
    {
        if (i && i <= missing)
        {
            continue;
        }
        auto file = file_device::open(f.file(i), writable);
        check(!posix_fadvise(file->descriptor(), 0, 0, POSIX_FADV_DONTNEED), "could not request cache eviction");
        sources.push_back(std::make_shared<generated>(f, i, file->identity(), false, writable));
        disks.push_back(sources.back());
        if (mode == scenario::bad_index || mode == scenario::bad_map || mode == scenario::torn || degraded)
        {
            files.push_back(std::make_shared<faulty>(file, i, inj));
        }
        else
        {
            files.push_back(file);
        }
    }
    const auto start = timer::now();
    auto store = checkpoint_store::assemble(files, writable);
    const auto epoch = store.sequence();
    const auto inspect = [&](const checkpoint_store& committed)
    {
        const seed_map map(committed);
        check(map.zones == f.zones && map.physical == f.physical, "unexpected map dimensions");
        // The page reference is the last 16 bytes, preceded by height and
        // entry count. Prove whether the very last key required replay.
        check(map.root.size() >= 25, "short paged root");
        decoder n{map.root, map.root.size() - 25};
        const auto entries = n.u64();
        check(entries == f.keys - (mode == scenario::cold ? 0 : 1), "unexpected checkpoint coverage");
        inj.map = checkpoint_store::media_size + map.offset + map.refs.front().slot * page;
        inj.index = checkpoint_store::media_size + map.root_page();
        std::cout << "checkpoint_entries=" << entries << '\n' << std::flush;
    };
    // Leave the final cold assembly free of preflight reads. Faults
    // require knowing the current protected slot before the opening.
    if (mode != scenario::cold)
    {
        inspect(store);
    }
    std::unique_ptr<stripe_array> a;
    try
    {
        a = std::make_unique<stripe_array>(std::move(store), std::move(disks), options());
    }
    catch (const error& e)
    {
        if (!reject)
        {
            throw;
        }
        check(
            (mode == scenario::torn && inj.cut && e.code == errc::io)
                || (mode == scenario::bad_index && inj.index_hits >= members && e.code == errc::unavailable)
                || (mode == scenario::bad_map && inj.map_hits >= members && e.code == errc::unavailable),
            "wrong fault or rejection"
        );
        std::cout << "rejected=" << e.what() << " map_hits=" << inj.map_hits << " index_hits=" << inj.index_hits << '\n'
                  << std::flush;
        return;
    }
    check(!reject, "fault accepted");
    check(
        a->writable() == writable && !a->journal_loss() && a->journal_layout().epoch == epoch + writable,
        "unexpected recovery mode"
    );
    std::cout << "epoch=" << epoch << " writable=" << writable << " missing=" << missing << " open_s=" << elapsed(start)
              << " open_peak_kib=" << peak_kib() << '\n'
              << std::flush;
    if (degraded)
    {
        check(inj.map_hits && inj.index_hits, "did not exercise fallback");
        std::cout << "map_hits=" << inj.map_hits << " index_hits=" << inj.index_hits << '\n' << std::flush;
    }
    if (mode == scenario::seal)
    {
        const auto z = f.zones - 1;
        const auto r = a->report_volume_zone("all", z);
        check(
            r.state == zone_state::closed && r.wp == f.model.lba(f.keys - 1) && !a->index_get(index_id, f.keys - 1),
            "unexpected last zone"
        );
        const auto before = a->journal_layout().epoch;
        check(
            a->append_volume("all", z, f.model.record(f.keys - 1), {}, true) == f.model.lba(f.keys - 1),
            "final stripe offset"
        );
        check(
            a->journal_layout().epoch == before && a->concurrency_stats().journal_groups > 0,
            "last stripe missing from journal"
        );
    }
    if (mode == scenario::cold)
    {
        check(a->offline_volume_bands("all") == a->zone_bands(), "cold volume routing");
        data_faults(*a, f, sources);
    }
    verify(*a, f);
    if (mode == scenario::cold)
    {
        a.reset();
        auto committed = checkpoint_store::assemble(files, false);
        check(committed.sequence() == epoch, "read-only checkpoint changed");
        inspect(committed);
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    if (argc != 2 && argc != 3)
    {
        std::cerr << "usage: shora_native_v9_dense LOGICAL_ZONES(1..51628) [raid0|raid10|raid5|raid6]\n";
        return 2;
    }
    std::uint32_t count = 0;
    const std::string_view in = argv[1];
    const auto parsed = std::from_chars(in.begin(), in.end(), count);
    require(
        parsed.ec == std::errc{} && parsed.ptr == in.end() && count && count <= hc620_logical,
        errc::invalid,
        "bad zone count"
    );
    const std::string_view name = argc == 3 ? argv[2] : "raid10";
    const std::array layouts{raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
    const auto* const found =
        std::ranges::find_if(layouts, [&](raid_layout layout) { return name == raid_config{layout, members}.name(); });
    require(found != layouts.end(), errc::invalid, "unsupported four-member layout");
    scratch files(count, *found);
    phase("reference", [&] { calibrate(files.model); });
    phase("seed", [&] { build(files); });
    phase("seal", [&] { open_phase(files, scenario::seal); });
    phase("bad_map", [&] { open_phase(files, scenario::bad_map); });
    phase("bad_index", [&] { open_phase(files, scenario::bad_index); });
    phase("torn", [&] { open_phase(files, scenario::torn); });
    phase("excess_loss", [&] { reject_missing(files); });
    phase(files.model.config.parity() ? "degraded" : "replay", [&] { open_phase(files, scenario::degraded); });
    phase("fold", [&] { open_phase(files, scenario::fold); });
    phase("cold", [&] { open_phase(files, scenario::cold); });
    std::uint64_t allocated = 0;
    for (unsigned i = 0; i < members; ++i)
    {
        for (bool data : {false, true})
        {
            struct stat st{};

            check(!lstat(files.file(i, data).c_str(), &st) && S_ISREG(st.st_mode), "missing scratch file");
            allocated += st.st_blocks * 512ULL;
        }
    }
    std::cout << "allocated_bytes=" << allocated << '\n' << std::flush;
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n' << std::flush;
    return 1;
}
