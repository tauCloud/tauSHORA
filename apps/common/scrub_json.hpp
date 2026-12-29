#pragma once
#include <tau/shora/fs/shora_fs.hpp>

#include <sstream>

namespace tau::shora::cli
{
inline std::string read_repair_json(const stripe_read_stats& stats, std::uint32_t members)
{
    std::ostringstream out;
    out << std::boolalpha << R"({"depth":)" << stats.repair_depth << R"(,"limit":)" << stripe_array::repair_queue_limit
        << R"(,"kib_per_second":)" << stats.repair_kib_per_second << R"(,"members":[)";
    for (std::uint32_t i = 0; i < members; ++i)
    {
        const auto& r = stats.repairs.at(i);
        out << (i ? "," : "") << R"({"member":)" << i << R"(,"findings":)" << r.findings << R"(,"queued":)" << r.queued
            << R"(,"repaired":)" << r.repaired << R"(,"dropped":)" << r.dropped << R"(,"unrepairable":)"
            << r.unrepairable << R"(,"failing":)" << r.failing << '}';
    }
    out << "]}";
    return out.str();
}

inline std::string scrub_json(const scrub_report& report, const shora_fs::scrub_files* owners = nullptr)
{
    constexpr std::array names{"data_shard", "parity", "index_page", "checkpoint_copy", "journal_copy", "tail_copy"};
    const auto number = [](std::uint32_t n) { return n == UINT32_MAX ? "null" : std::to_string(n); };
    std::ostringstream out;
    out << std::boolalpha << R"({"complete":)" << report.complete << R"(,"stripes":)" << report.stripes
        << R"(,"errors":)" << report.errors << R"(,"unrepairable":)" << report.unrepairable << R"(,"interrupted":)"
        << report.interrupted << R"(,"omitted":)" << report.errors - report.findings.size() << R"(,"repaired_zones":)"
        << report.repaired_zones << R"(,"repaired_shards":)" << report.repaired_shards << R"(,"repaired_metadata":)"
        << report.repaired_metadata << R"(,"failed_zones":)" << report.failed_zones << R"(,"resolved":)"
        << report.resolved() << R"(,"counts":{)";
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        out << (i ? "," : "") << json_quote(names[i]) << ':' << report.counts[i];
    }
    out << R"(},"findings":[)";
    bool comma = false;
    for (const auto& f : report.findings)
    {
        out << (comma ? "," : "") << R"({"kind":)" << json_quote(names.at(static_cast<std::size_t>(f.kind)))
            << R"(,"member":)" << number(f.member) << R"(,"zone":)" << number(f.zone) << R"(,"stripe":)"
            << number(f.stripe) << R"(,"object":)" << f.object << R"(,"generation":)" << f.generation << R"(,"first":)"
            << f.first << R"(,"length":)" << f.length << R"(,"repairable":)" << f.repairable << '}';
        comma = true;
    }
    out << ']';
    if (owners)
    {
        out << R"(,"files_complete":)" << owners->complete << R"(,"ranges_omitted":)"
            << owners->total - owners->ranges.size() << R"(,"ranges":[)";
        comma = false;
        for (const auto& r : owners->ranges)
        {
            out << (comma ? "," : "") << R"({"finding":)" << r.finding << R"(,"ino":)" << r.ino << R"(,"first":)"
                << r.first << R"(,"end":)" << r.end;
            if (!r.path.empty())
            {
                constexpr auto digits = "0123456789abcdef";
                out << R"(,"path_hex":")";
                for (unsigned char ch : r.path)
                {
                    out << digits[ch >> 4] << digits[ch & 15];
                }
                out << '"';
            }
            out << '}';
            comma = true;
        }
        out << ']';
    }
    out << '}';
    return out.str();
}

// Keep the filesystem checker's own output and exit status independent
// of damage elsewhere in the array.
inline void scrub_diagnostics(std::ostream& out, stripe_array& array, const std::string& volume, bool bounded = false)
{
    if (array.rebuild_status())
    {
        return;
    }
    const auto report = array.scrub_media();
    if (!report.clean())
    {
        const auto owners = shora_fs::affected_files(array, volume, report, bounded);
        out << scrub_json(report, &owners) << '\n';
    }
}
} // namespace tau::shora::cli
