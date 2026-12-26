#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <numeric>
#include <random>

namespace tau::shora::test
{
namespace
{
struct verification_fixture
{
    std::vector<std::string> paths;
    byte_buffer expected;

    explicit verification_fixture(const std::filesystem::path& dir, std::size_t size, std::size_t overwrites)
        : expected(size)
    {
        zoned_file_set members;
        for (unsigned i = 0; i < 4; ++i)
        {
            paths.push_back((dir / ("member" + std::to_string(i))).string());
            auto member = file_zoned_device::create(paths.back(), {4096, 2048, 2048, 0, 0}, 10, 32_MiB);
            members.metadata.push_back(member->metadata());
            members.data.push_back(member);
        }
        array_options options;
        options.format_version = 9;
        options.journal_bytes = 4_MiB;
        stripe_array a(
            checkpoint_store::create(members.metadata, {raid_layout::raid10, 4}, "verify"),
            members.data,
            8,
            64_KiB,
            false,
            options
        );
        a.create_volume("vol", 8);
        {
            shora_fs fs(a, "vol", shora_fs::mode::format, 4096, 3);
            auto sub = fs.mkdir("dir").ino;
            auto target = fs.create("data", sub).ino;
            auto other = fs.create("other").ino;
            fs.write(other, 0, byte_buffer(128_KiB, 0x8b));
            for (std::size_t i = 0; i < size; ++i)
            {
                expected[i] = static_cast<std::uint8_t>((i % 4096) * 31 + i / 4096);
            }
            fs.write(target, 0, expected);
            std::vector<std::size_t> pages(size / 4096);
            std::iota(pages.begin(), pages.end(), 0);
            std::mt19937 rng(32); // NOLINT(bugprone-random-generator-seed) Reproducible overwrite order.
            std::shuffle(pages.begin(), pages.end(), rng);
            for (std::size_t i = 0; i < overwrites; ++i)
            {
                auto offset = pages.at(i) * 4096;
                auto data = std::span(expected).subspan(offset, 4096);
                std::ranges::fill(data, static_cast<std::uint8_t>(i * 11));
                fs.write(target, offset, data);
            }
            // A partial page followed by a sparse region and a short EOF page.
            const byte_buffer suffix(187, 0x34);
            fs.write(target, size, suffix);
            expected.insert(expected.end(), suffix.begin(), suffix.end());
            fs.write(target, size + 3 * 4_KiB, suffix);
            expected.resize(size + 3 * 4_KiB);
            expected.insert(expected.end(), suffix.begin(), suffix.end());
            fs.sync();
        }
        a.close();
    }

    std::unique_ptr<stripe_array> open(bool writable = false) const
    {
        auto members = open_zoned_files(paths, writable);
        return std::make_unique<stripe_array>(checkpoint_store::assemble(members.metadata, writable), members.data);
    }

    void break_proof() const
    {
        auto a = open(true);
        // Corrupt the first checkpoint of the untouched second file
        // while retaining both the array and slot envelopes.
        for (std::uint32_t slot = 0; slot < 100; ++slot)
        {
            byte_buffer raw;
            for (unsigned j = 0; j < 2; ++j)
            {
                auto half = a->index_get("fs/vol", slot * 2 + j);
                if (half)
                {
                    raw.insert(raw.end(), half->begin(), half->end());
                }
            }
            if (raw.size() != 64 || raw[0] != 6)
            {
                continue;
            }
            raw[10] ^= 1;
            auto put = [&](std::uint32_t n)
            {
                for (unsigned j = 0; j < 4; ++j)
                {
                    raw[60 + j] = static_cast<std::uint8_t>(n >> (8 * j));
                }
            };
            put(slot);
            put(crc32c(raw));
            std::array<paged_index::index_change, 2> changes{};
            for (unsigned j = 0; j < 2; ++j)
            {
                paged_index::index_payload half{};
                std::ranges::copy(std::span(raw).subspan(std::size_t{32} * j, 32), half.begin());
                changes[j] = {slot * 2 + j, half};
            }
            a->index_apply("vol", "fs/vol", changes, {}, a->acquire_volume("vol"));
            a->close();
            return;
        }
        throw std::runtime_error("offline verification fixture needs a live partial checksum");
    }
};
} // namespace

void shorafs_verify_tests()
{
    temp_directory dir;
    verification_fixture fixture(dir.path, 2_MiB, 128);
    byte_buffer actual;
    const shora_fs::verification_sink sink{
        [&](const auto& f) { actual.assign(f.size, 0); },
        [&](auto offset, auto bytes)
        {
            check(offset <= actual.size() && bytes.size() <= actual.size() - offset, "verification callback bounds");
            std::ranges::copy(bytes, std::span(actual).subspan(offset).begin());
        }
    };
    auto verify = [&](stripe_array& a, const std::string& path = "/dir/data", std::size_t budget = 1_MiB)
    { return shora_fs::verify_file(a, "vol", path, sink, budget); };
    {
        auto a = fixture.open();
        rejects([&] { (void)verify(*a, "/dir/data", 128); });
        rejects([&] { (void)verify(*a, "/dir"); });
        rejects([&] { (void)verify(*a, "/dir/../other"); });
        check(actual.empty(), "no data on plan overflow or invalid path");
        auto stats = verify(*a);
        check(
            actual == fixture.expected && stats.ordered_jumps < stats.logical_jumps && stats.windows < stats.segments
                && stats.plan_bytes <= 1_MiB && stats.read_bytes * 4 <= stats.live_bytes * 5,
            "Format 3 ordered read yields original logical bytes under the budget"
        );
        check(shora_fs::fsck(*a, "vol").clean(), "ordinary fsck remains available");
    }
    {
        auto a = fixture.open(true);
        rejects([&] { (void)verify(*a); });
    }
    fixture.break_proof();
    auto damaged = fixture.open();
    rejects([&] { (void)verify(*damaged); });
    rejects([&] { shora_fs fs(*damaged, "vol", shora_fs::mode::check); });
    const auto report = shora_fs::fsck(*damaged, "vol");
    check(report.complete && !report.clean(), "offline digest did not repair or hide CRC damage");
}
} // namespace tau::shora::test
