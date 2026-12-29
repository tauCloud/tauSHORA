// Logical payload model. No member I/O, filesystem mount or log codec.
#include <tau/shora/fs/dirty_set.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <random>
#include <string_view>

#include <malloc.h>

namespace
{
using namespace tau::shora;
using key = dirty_set::key;
constexpr auto unit = dirty_set::page_size;
constexpr std::size_t writes = 65536;
constexpr std::size_t segment = 256;
constexpr std::size_t ring = 16 * segment;
constexpr auto frame = 2 * unit; // one page plus framing, rounded to 4 KiB

std::vector<key> trace(std::string_view name)
{
    std::mt19937_64 random(47); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::vector<std::uint64_t> weights;
    std::uint64_t total = 0;
    for (unsigned rank = 1; rank <= 8192; ++rank)
    {
        total += (1ULL << 40) / rank;
        weights.push_back(total);
    }
    std::vector<key> result;
    for (unsigned i = 0; i < writes; ++i)
    {
        if (name == "uniform")
        {
            result.push_back({2, random() % 65536 * unit});
        }
        else if (name == "zipf")
        {
            auto at = std::upper_bound(weights.begin(), weights.end(), random() % total);
            result.push_back({2, (at - weights.begin()) * unit});
        }
        else if (name == "rewrite")
        {
            result.push_back({2, i % 16 * unit});
        }
        else if (name == "create")
        {
            result.push_back({10 + i, 0});
        }
        else
        {
            // A circular journal, new files and independent sparse overwrites.
            auto choice = random() % 4;
            result.push_back(
                choice < 2    ? key{2, random() % 16 * unit}
                : choice == 2 ? key{10 + i, 0}
                              : key{3, random() % 65536 * unit}
            );
        }
    }
    return result;
}

void simulate(
    std::string_view name,
    const std::vector<key>& input,
    std::string_view mode,
    dirty_set::policy options,
    std::size_t period
)
{
    options.retain_hot = mode == "hot";
    dirty_set pages(ring, options);
    std::uint64_t head = 0;
    std::uint64_t base = 0;
    std::uint64_t now = 0;
    std::uint64_t placed = 0;
    std::uint64_t commands = 0;
    std::uint64_t used = 0;
    std::uint64_t peak = 0;
    std::size_t resident = 0;
    auto occupied = [&]
    {
        // A partially consumed segment cannot be reused. Sample copies
        // before advancing the base, while both versions occupy the ring.
        auto count = head - base / segment * segment;
        require(count <= ring, errc::no_space, "simulated ring overflow");
        peak = std::max(peak, count);
        return count;
    };
    auto service = [&](bool drain)
    {
        auto end = std::min(head, (base / segment + 1) * segment);
        dirty_set::request turn{end, now};
        turn.ring_percent = occupied() * 100 / ring;
        turn.reserved_percent = pages.size() * 100 / (ring / 4);
        turn.tail_pages = placed % options.stripe_pages;
        turn.drain = drain;
        auto plan = pages.select(turn);
        if (!plan.through)
        {
            return;
        }
        for (auto p : plan.carry)
        {
            require(pages.carry(p.id, p.lsn, ++head), errc::invalid, "stale simulated copy");
        }
        occupied();
        for (auto p : plan.write)
        {
            require(pages.erase(p.id, p.lsn), errc::invalid, "stale simulated placement");
        }
        placed += plan.write.size();
        commands += !plan.write.empty();
        base = plan.through;
    };
    for (auto id : input)
    {
        pages.write(id, ++head, ++now);
        used += occupied();
        resident = std::max(resident, pages.size());
        if (mode == "immediate" || !(now % period))
        {
            service(mode == "immediate");
        }
    }
    // Charge every survivor, including copies from the last normal turn.
    while (pages.size())
    {
        service(true);
    }
    std::cout << name << ',' << mode << ',' << placed * unit << ',' << commands << ',' << head * frame << ','
              << (head - input.size()) * frame << ',' << used * frame / input.size() << ',' << peak * frame << ','
              << resident << '\n';
}

std::size_t heap()
{
    auto m = mallinfo2();
    return m.uordblks + m.hblkhd;
}

template <class Operation>
void measure(std::string_view label, std::size_t count, Operation operation)
{
    using clock = std::chrono::steady_clock;
    auto start = clock::now();
    for (std::size_t i = 0; i < count; ++i)
    {
        operation(i);
    }
    auto ns = std::chrono::duration<double, std::nano>(clock::now() - start).count();
    std::cout << label << ',' << count << ',' << ns / count << '\n';
}

void scale(std::size_t count)
{
    require(count >= 256, errc::invalid, "need at least 256 pages");
    std::cout << "operation,count,ns_per_operation\n" << std::flush;
    auto before = heap();
    dirty_set set(count);
    measure("insert", count, [&](auto i) { set.write({2, unit * i}, i + 1, 0); });
    auto bytes = heap() - before;
    std::cerr << "heap_bytes=" << bytes << " bytes_per_page=" << static_cast<double>(bytes) / count << '\n';
    auto samples = std::min<std::size_t>(count, 1000000);
    std::mt19937_64 random(47); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    measure(
        "find",
        samples,
        [&](auto)
        {
            auto index = random() % count;
            auto item = set.find({2, unit * index}, 0);
            require(item && item->lsn == index + 1, errc::invalid, "scale lookup");
        }
    );
    measure(
        "select_256",
        10000,
        [&](auto)
        {
            auto plan = set.select({256, 1});
            require(plan.write.size() == 256, errc::invalid, "scale placement");
        }
    );
    measure(
        "pin_unpin",
        10000,
        [&](auto)
        {
            set.pin({2, 0});
            set.unpin({2, 0});
        }
    );
    set.pin({2, 0});
    measure(
        "idle_all_pinned",
        10000,
        [&](auto) { require(!set.select({count, 1000}).through, errc::invalid, "scale pin coverage"); }
    );
    set.unpin({2, 0});
    measure(
        "carry",
        samples,
        [&](auto i) { require(set.carry({2, unit * i}, i + 1, count + i + 1), errc::invalid, "scale copy"); }
    );
    measure("rewrite", samples, [&](auto i) { set.write({2, random() % count * unit}, count + samples + i + 1, 1); });
    require(set.size() == count, errc::invalid, "scale supersession");
    measure(
        "find_erase",
        samples,
        [&](auto i)
        {
            key id{2, unit * i};
            auto item = set.find(id, 1);
            require(item && set.erase(id, item->lsn), errc::invalid, "scale removal");
        }
    );
    require(set.size() == count - samples, errc::invalid, "scale final count");
}

template <class Number>
void parse(std::string_view arg, Number& value)
{
    auto result = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    require(result.ec == std::errc{} && result.ptr == arg.data() + arg.size(), errc::invalid, "invalid number");
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc == 3 && std::string_view(argv[1]) == "--scale")
        {
            std::size_t count = 0;
            parse(argv[2], count);
            scale(count);
            return 0;
        }
        dirty_set::policy p;
        std::size_t period = 128;
        for (int i = 1; i < argc; i += 2)
        {
            require(i + 1 < argc, errc::invalid, "missing policy value");
            auto option = [&](std::string_view name, auto& value)
            {
                if (name != argv[i])
                {
                    return false;
                }
                parse(argv[i + 1], value);
                return true;
            };
            require(
                option("--batch-ms", p.batch_ms) || option("--promote-ms", p.promote_ms)
                    || option("--decay-ms", p.decay_ms) || option("--idle-ms", p.idle_ms)
                    || option("--max-age-ms", p.max_age_ms) || option("--promote-rewrites", p.promote_rewrites)
                    || option("--low", p.low_percent) || option("--high", p.high_percent)
                    || option("--critical", p.critical_percent) || option("--stripe-pages", p.stripe_pages)
                    || option("--ticket-pages", p.ticket_pages) || option("--service-writes", period),
                errc::invalid,
                "unknown policy option"
            );
        }
        require(period, errc::invalid, "empty service period");
        std::cout << "trace,policy,hdd_bytes,hdd_commands,log_bytes,carry_bytes,"
                     "mean_ring_bytes,peak_ring_bytes,peak_dirty_pages\n";
        for (const auto* name : {"uniform", "zipf", "rewrite", "create", "mixed"})
        {
            auto input = trace(name);
            for (const auto* mode : {"immediate", "age", "hot"})
            {
                simulate(name, input, mode, p, period);
            }
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
