#pragma once
#include <tau/shora/base/base.hpp>

#include <functional>
#include <memory>

namespace tau::shora
{
// Local, same-UID, one-request-per-connection administration. The owning event
// loop calls poll(); socket clients never execute storage mutations on a thread.
class control_server
{
public:
    using command_handler = std::function<std::string(const std::vector<std::string>&)>;
    static constexpr std::size_t max_packet = 64 * 1024, max_arguments = 64;
    control_server(const std::string& path, command_handler handler);
    ~control_server();
    control_server(const control_server&) = delete;
    control_server& operator=(const control_server&) = delete;
    void poll();

private:
    struct state_data;
    std::unique_ptr<state_data> state_;
};

// Sends exactly once. A timeout/disconnect after sending is ambiguous: inspect
// durable status and the expected catalog sequence before attempting a retry.
std::string control_request(
    const std::string& path,
    const std::vector<std::string>& arguments,
    unsigned timeout_ms = 30000
);
} // namespace tau::shora
