#pragma once
#include <tau/shora/fs/shora_fs.hpp>

#include <charconv>
#include <sstream>

namespace tau::shora::cli
{
struct growth_request
{
    std::uint32_t zones = 0, pages = 0;
    bool apply = false;

    explicit growth_request(std::span<const std::string> options)
    {
        bool have_zones = false;
        bool have_pages = false;
        for (std::size_t i = 0; i < options.size(); ++i)
        {
            const auto& flag = options[i];
            if (flag == "--apply" && !apply)
            {
                apply = true;
                continue;
            }
            const bool data = flag == "--zones";
            require(
                (data ? !have_zones : flag == "--metadata-pages" && !have_pages) && i + 1 < options.size(),
                errc::invalid,
                "unknown, duplicate or incomplete grow option"
            );
            const auto& text = options[++i];
            auto& value = data ? zones : pages;
            const auto* const end = text.data() + text.size();
            const auto [ptr, ec] = std::from_chars(text.data(), end, value);
            require(ec == std::errc{} && ptr == end, errc::invalid, "expected an unsigned 32-bit target");
            (data ? have_zones : have_pages) = true;
        }
        require(have_zones || have_pages, errc::invalid, "grow needs --zones or --metadata-pages");
    }

    std::string json(const shora_fs::growth_plan& plan) const
    {
        std::ostringstream out;
        out << std::boolalpha << R"({"applied":)" << (apply && plan.changed()) << R"(,"changed":)" << plan.changed()
            << R"(,"pool_zones":)" << plan.pool_zones << R"(,"target_pool_zones":)" << plan.target_pool_zones
            << R"(,"volume_zones":)" << plan.volume_zones << R"(,"target_volume_zones":)" << plan.target_volume_zones
            << R"(,"metadata_pages":)" << plan.metadata_pages << R"(,"target_metadata_pages":)"
            << plan.target_metadata_pages << R"(,"capacity_bytes":)" << plan.capacity_bytes
            << R"(,"target_capacity_bytes":)" << plan.target_capacity_bytes << '}';
        return out.str();
    }
};
} // namespace tau::shora::cli
