#pragma once
#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/meta/write_log.hpp>

namespace tau::shora
{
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

    static write_log::binding bind(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        mode layout = mode::mirror
    );
    static void detach(const zoned_file_set& members, const std::string& volume, const write_log::devices& logs);

private:
    static write_log::binding transition(
        const zoned_file_set& members,
        const std::string& volume,
        const write_log::devices& logs,
        bool binding
    );
};
} // namespace tau::shora
