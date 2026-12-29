#include <tau/shora/fs/shora_fs.hpp>

namespace tau::shora
{
// A checker can fail to open on the very first damaged extent. Read the
// metadata independently for attribution, without returning a partial mount.
shora_fs::scrub_files shora_fs::affected_files(
    stripe_array& array,
    const std::string& volume,
    const scrub_report& report,
    bool bounded
)
{
    try
    {
        const shora_fs fs(
            array,
            volume,
            bounded ? mode::bounded_check : mode::check,
            0,
            2,
            {},
            nullptr,
            log_access::ordinary,
            {},
            true
        );
        return fs.affected_files(report);
    }
    catch (const error&)
    {
        scrub_files unavailable;
        unavailable.complete = false;
        return unavailable;
    }
}

shora_fs::scrub_files shora_fs::affected_files(const scrub_report& report) const
{
    scrub_files result;
    result.complete = report.errors == report.findings.size();
    if (std::ranges::none_of(report.findings, &scrub_finding::length))
    {
        return result;
    }
    const auto path = [&](const file& f)
    {
        // Keep even a deeply nested or unlinked name within the control
        // packet bound. Bounded readers have no in-memory parent directory.
        std::string name;
        for (const auto* entry = &f;;)
        {
            if (entry->parent == unlinked || name.size() + entry->name.size() + 1 > 192)
            {
                return std::string{};
            }
            name.insert(0, "/" + entry->name);
            if (entry->parent == root)
            {
                return name;
            }
            if (bounded_)
            {
                return std::string{};
            }
            entry = &nodes_.at(entry->parent).info;
        }
    };
    const auto zones = array_.report_volume(volume_);
    const auto visit = [&](const inode& item)
    {
        const auto match = [&](const extent& run)
        {
            // Volume zone numbers need not equal array zone numbers.
            const auto logical = zones.at(run.lba / zone_length_).logical;
            const auto start = (run.lba % zone_length_) * array_.block_size();
            for (std::size_t i = 0; i < report.findings.size(); ++i)
            {
                const auto& d = report.findings[i];
                if (d.zone != logical || d.generation != run.generation || !d.length)
                {
                    continue;
                }
                const auto first = std::max(start, d.first);
                const auto end = std::min(start + run.length, d.first + d.length);
                if (first < end && ++result.total <= scrub_report::limit)
                {
                    result.ranges.push_back(
                        {i, item.info.ino, run.offset + first - start, run.offset + end - start, path(item.info)}
                    );
                }
            }
        };
        if (version_ >= 3)
        {
            walk_tree(item, match);
        }
        else
        {
            for (const auto& [offset, run] : item.extents())
            {
                (void)offset;
                match(run);
            }
        }
    };
    if (bounded_)
    {
        auto previous = next_;
        for (auto slot = head_; slot != none;)
        {
            try
            {
                visit(decode_inode(slot, previous));
            }
            catch (const error&)
            {
                result.complete = false;
                break; // The next link may itself be unreadable.
            }
        }
    }
    else
    {
        for (const auto& [ino, item] : nodes_)
        {
            (void)ino;
            try
            {
                visit(item);
            }
            catch (const error&)
            {
                // A lost extent page need not hide unrelated file owners.
                result.complete = false;
            }
        }
    }
    return result;
}
} // namespace tau::shora
