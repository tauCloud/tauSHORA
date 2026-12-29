#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>

namespace tau::shora
{
void shora_fs::fsck_scan::plan(std::string action)
{
    ++report.planned;
    if (report.findings.size() < 128)
    {
        report.findings.push_back(std::move(action));
    }
}

void shora_fs::fsck_scan::fix(std::uint32_t target, encoder payload, const char* reason)
{
    require(
        changes.size() < paged_index::max_deferred_changes / 2,
        errc::no_space,
        "fsck exceeds atomic repair budget"
    );
    require(changes.emplace(target, std::move(payload)).second, errc::corrupt, "conflicting fsck repairs");
    plan("inode " + std::to_string(ino) + " slot " + std::to_string(target) + " " + reason);
}

void shora_fs::finish_slot(decoder& d, std::uint32_t slot) const
{
    if (std::ranges::all_of(d.bytes.subspan(d.pos), [](auto b) { return !b; }))
    {
        return;
    }
    // Names are variable length. Unexpected trailing bytes might be a
    // lost suffix, so only fixed-size formats can be canonicalized.
    require(!catalogue_ && scan_ && slot != none, errc::corrupt, "nonzero slot padding");
    encoder payload;
    payload.bytes.assign(d.bytes.begin(), d.bytes.begin() + static_cast<std::ptrdiff_t>(d.pos));
    scan_->fix(slot, std::move(payload), "zero unused slot padding");
}

shora_fs::fsck_report shora_fs::fsck(stripe_array& array, const std::string& volume, bool repair)
{
    auto lease = array.acquire_volume(volume);
    fsck_scan scan;
    auto& report = scan.report;
    try
    {
        require(!array.journal_loss(), errc::corrupt, "proven journal loss prevents trustworthy fsck");
        // Always start with the check path. In particular every extent is
        // read and validated even when a writable array was passed.
        shora_fs checked(array, volume, mode::check, 0, 2, lease, &scan);
        require(!report.planned || report.transaction < UINT64_MAX, errc::bounds, "fsck transaction exhausted");
        require(!checked.catalogue_ || !report.planned, errc::corrupt, "invalid Format 4 live tree");
        report.complete = true;
        require(!repair || !checked.catalogue_, errc::unsupported, "Format 4 fsck is read-only");
        if (repair && report.planned)
        {
            // This tree can finish enrollment before native/checksums.
            // Match offline CLI admission even for direct library callers.
            require(
                array.redundancy_restored() && !array.maintenance_status() && !array.rebuild_status(),
                errc::resource,
                "finish native jobs before filesystem repair"
            );
            require(
                array.writable() && array.index_writable(checked.index_),
                errc::read_only,
                "fsck repair requires a writable array and index"
            );
            checked.writable_ = true;
            edit tx(checked);
            for (auto& [slot, payload] : scan.changes)
            {
                tx.put(slot, std::move(payload));
            }
            tx.publish();
            array.flush();
            report.transaction = checked.transaction_;
        }
    }
    catch (const error& e)
    {
        if (report.complete)
        {
            // A failed publication or barrier has an unknown outcome. The
            // caller must assemble again, never replay a cached plan.
            throw;
        }
        std::string location;
        if (scan.ino)
        {
            location += " inode " + std::to_string(scan.ino);
        }
        if (scan.slot != none)
        {
            location += " slot " + std::to_string(scan.slot);
        }
        report.findings.push_back("unsafe" + location + " " + e.what());
        report.planned = 0;
        return std::move(scan.report);
    }
    if (repair && report.planned)
    {
        // Keep the lease but drop the diagnostic view. The normal strict
        // checker must now accept the committed image without any overrides.
        shora_fs verified(array, volume, mode::check, 0, 2, lease, nullptr);
        require(verified.transaction_ == report.transaction, errc::corrupt, "fsck transaction mismatch");
        report.repaired = report.planned;
    }
    return std::move(scan.report);
}
} // namespace tau::shora
