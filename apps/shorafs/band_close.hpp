#pragma once

#include <tau/shora/base/base.hpp>
#include <tau/shora/base/config.hpp>

#include <ostream>

namespace tau::shora::cli
{
enum class band_close_mode
{
    automatic,
    immediate,
    deferred
};

struct band_close_policy
{
    band_close_mode requested = band_close_mode::automatic;
    bool deferred = false;

    // Resolve on the read-only probe. The array still checks leases,
    // physical headroom and the size of each individual ticket.
    void resolve(bool physical, bool writable_pipeline, std::uint32_t format, std::uint32_t native)
    {
        const bool eligible = writable_pipeline && !per_request_durability && format == 3 && native == 9;
        require(
            requested != band_close_mode::deferred || eligible,
            errc::invalid,
            "--defer-band-close requires Format 3 on native v9 with writable --pipeline-writes"
        );
        deferred =
            eligible && (requested == band_close_mode::automatic ? physical : requested == band_close_mode::deferred);
    }

    void append(std::ostream& out) const
    {
        out << (deferred ? R"(,"defer_band_close":1)" : R"(,"immediate_band_close":1)");
        out << R"(,"band_close_auto":)" << (requested == band_close_mode::automatic);
    }
};
} // namespace tau::shora::cli
