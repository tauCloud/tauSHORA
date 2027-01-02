// Real v9 trees on sparse members. Only the four spindle clocks enter
// the result. Each operation starts with new handles and cold caches.
#include <tau/shora/fs/logged_session.hpp>
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <atomic>
#include <iomanip>
#include <numeric>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
constexpr auto page = 4_KiB;

struct fixture
{
    v9_rig rig{{raid_layout::raid10, 4}, 28, 4_GiB};
    write_log::devices logs{
        std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler),
        nullptr
    };

    void measure(std::string_view name, auto run)
    {
        rig.restart();
        std::atomic<std::uint64_t> singles = 0;
        const auto model = std::make_shared<timing_model>(4, log_member(false));
        for (unsigned i = 0; i < 4; ++i)
        {
            rig.metadata.simulated[i]->before_read = [&](auto, auto n) { singles += n == page; };
            const auto member = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
            rig.metadata.devices[i] = member.metadata;
            rig.devices[i] = member.data;
        }
        auto print = [&](std::string_view label, const member_io_counters& stats, auto small, auto ns)
        {
            std::cout << name << ',' << label << ',' << stats.commands << ',' << stats.reads << ',' << small << ','
                      << stats.data_reads << ',' << stats.read_bytes << ',' << stats.other_seeks << ','
                      << static_cast<double>(ns) / 1e9 << '\n'
                      << std::flush;
        };
        member_io_counters last{};
        std::uint64_t start = 0;
        std::uint64_t previous = 0;
        write_log_fence::progress step = [&](std::string_view label)
        {
            auto now = model->sync();
            auto totals = model->totals();
            print(label, totals - last, singles - previous, now - start);
            start = now;
            last = totals;
            previous = singles;
        };
        run(step);
        print("total", model->totals(), singles.load(), model->sync());
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    void run(unsigned mib)
    {
        {
            auto array = rig.create(24);
            array->create_volume("files", 24);
            shora_fs fs(*array, "files", shora_fs::mode::format, 131072, 3);
            const auto ino = fs.create("large").ino;
            const byte_buffer data(1_MiB);
            for (unsigned i = 0; i < mib; ++i)
            {
                fs.write(ino, i * 1_MiB, data);
            }
            fs.sync();
            array->close();
        }
        rig.restart();
        write_log_fence::bind(members(), "files", logs, write_log_fence::mode::single, 512);
        std::vector<unsigned> positions(mib * 256UL);
        std::iota(positions.begin(), positions.end(), 0U);
        std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Same pages on each build.
        std::ranges::shuffle(positions, rng);
        positions.resize(positions.size() * 35 / 100 / 32 * 32);
        {
            logged_session fs(members(), "files", logs, logged_session::mode::writable);
            const byte_buffer image(page);
            std::size_t installed = 0;
            for (auto at : positions)
            {
                fs.write(2, at * page, image);
                if (fs.stats().visible - fs.stats().applied >= 16384)
                {
                    installed += fs.drain_step(16384, true).pages;
                    rig.metadata.scheduler->trace.clear();
                }
            }
            while (fs.stats().applied != fs.stats().visible)
            {
                const auto turn = fs.drain_step(16384, true);
                check(turn.edits || turn.fold || turn.remap, "stalled installation");
                installed += turn.pages;
            }
            check(installed == positions.size(), "wrong installed page count");
            std::cerr << mib << " MiB, " << installed << " installed pages\n";
        }
        std::cout << std::fixed << std::setprecision(4)
                  << "operation,stage,commands,reads,metadata_4k,data_reads,read_bytes,seeks,seconds\n";
        measure(
            "logged_mount",
            [&](const auto&) { logged_session fs(members(), "files", logs, logged_session::mode::writable); }
        );
        measure("detach", [&](const auto& step) { write_log_fence::detach(members(), "files", logs, step); });
        measure(
            "mount",
            [&](const auto&)
            {
                auto array = rig.open();
                shora_fs fs(*array, "files", shora_fs::mode::mount);
                std::cerr << array->index_stats("fs/files").used_pages << " file index pages\n";
            }
        );
        measure(
            "audit",
            [&](const auto&)
            {
                auto store = checkpoint_store::assemble(rig.metadata.devices, false);
                check(stripe_array::audit_media(std::move(store), rig.devices, false).clean(), "native audit failed");
            }
        );
        measure(
            "fsck",
            [&](const auto& step)
            {
                auto array = rig.open(false);
                step("assemble");
                check(array->scrub_media().clean(), "scrub failed");
                step("scrub");
                const auto report = shora_fs::fsck(*array, "files");
                check(report.clean(), "fsck failed");
                std::cerr << report.extents << " extents\n";
                step("filesystem");
            }
        );
        measure(
            "bind",
            [&](const auto&)
            {
                logs[0] =
                    std::make_shared<v9_device>(std::make_shared<v9_media>("fresh", 4_GiB), rig.metadata.scheduler);
                write_log_fence::bind(members(), "files", logs, write_log_fence::mode::single, 512);
            }
        );
    }
};
} // namespace

int main(int argc, char** argv)
{
    const auto mib = argc == 2 ? std::stoul(argv[1]) : 512UL;
    tau::shora::test::check(mib >= 64 && mib <= 4096, "expected 64 to 4096 MiB");
    fixture{}.run(static_cast<unsigned>(mib));
}
