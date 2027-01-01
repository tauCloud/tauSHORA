#pragma once
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/meta/paged_index.hpp>
#include <tau/shora/meta/scrub.hpp>
#include <tau/shora/meta/write_log.hpp>

#include <functional>
#include <string_view>

namespace tau::shora
{
class stripe_array;
class shora_fs;

// Clean decoded pages per tree. Leave headroom for the radix paths.
struct logged_index_cache
{
    std::size_t checksums = 8192;
    std::size_t files = paged_index::max_logged_cache_pages;
    // Optional lower ceiling on suffix growth. Existing roots remain readable.
    std::uint32_t suffix_pairs = 12U << 20;
};

// RFC 0047 stage 2. Supply the whole offline array and ordered, exclusive
// log devices. A missing mirror leg must never select single-device mode.
class write_log_fence
{
public:
    enum class mode
    {
        mirror,
        single
    };

    // File arena for distinct, aligned 4 KiB overwrites at this binding.
    struct arena_plan
    {
        std::uint64_t pages = 0, live_slots = 0, overwrites = 0, recommended_pages = 0;
    };

    static write_log::binding bind(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        mode layout = mode::mirror,
        std::optional<std::uint32_t> log_block = {},
        arena_plan* plan = nullptr
    );
    // Called after each offline stage, including repeated verification.
    using progress = std::function<void(std::string_view)>;
    static void detach(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        const progress& done = {}
    );

    // Verify the base and replay under exclusive leases. Repair only
    // native media. Repeat after interruption, even with a committed suffix.
    static scrub_report repair(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs
    );

private:
    friend class logged_session;
    enum class access
    {
        inspect,
        writer,
        repair
    };
    static void resume(stripe_array& array);
    static void verify_checkpoint(stripe_array& array);
    static void verify(stripe_array& array, const progress& done = {});
    static write_log::binding detach_drained(shora_fs& fs, const write_log::devices& logs, const progress& done);
    static std::unique_ptr<stripe_array> open(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        access purpose,
        std::optional<std::uint64_t> lost_leg_bytes,
        write_log::binding& config,
        logged_index_cache cache = {64, 64}
    );
    static write_log::binding transition(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        bool binding,
        std::optional<std::uint32_t> log_block = {},
        arena_plan* plan = nullptr,
        const progress& done = {}
    );
};
} // namespace tau::shora
