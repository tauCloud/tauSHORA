#pragma once
#include <tau/shora/base/base.hpp>
#include <functional>
#include <memory>

namespace tau::shora {
// Local, same-UID, one-request-per-connection administration. The owning event
// loop calls poll(); socket clients never execute storage mutations on a thread.
class ControlServer {
public:
    using Handler = std::function<std::string(const std::vector<std::string>&)>;
    static constexpr std::size_t max_packet = 64 * 1024, max_arguments = 64;
    ControlServer(const std::string& path, Handler handler);
    ~ControlServer();
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;
    void poll();
private:
    struct State;
    std::unique_ptr<State> state_;
};
// Sends exactly once. A timeout/disconnect after sending is ambiguous: inspect
// durable status and the expected catalog sequence before attempting a retry.
std::string control_request(const std::string& path, const std::vector<std::string>& arguments,
                            unsigned timeout_ms = 30000);
}
