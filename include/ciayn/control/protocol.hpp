// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Control protocol v1 (M15 §2.1): newline-delimited JSON over the control
// socket. One request object per line:
//   {"v":1, "id":<any scalar>, "cmd":"<command>", ...arguments}
// One response object per request, in request order per client:
//   {"v":1, "id":<echoed>, "ok":true,  "result":{...}}
//   {"v":1, "id":<echoed>, "ok":false, "error":{"code":"...", "message":"...", "params":[...]}}
//
// Commands: hello, get_status, get_parameters, set_parameters, load_preset,
// get_ticket; M17 (additive): load_config (a complete configuration, one
// ticket), adopt_preset / detach_preset (identity only, answered at once). set_parameters / load_preset answer with the ticket object
// once the ticket is terminal or after 250 ms (then "state":"pending").
//
// Control thread only.

#include <ciayn/control/control_server.hpp>
#include <ciayn/control/json.hpp>
#include <ciayn/control/live_controller.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ciayn::control {

inline constexpr int protocol_version = 1;

struct ProtocolOptions {
    std::chrono::milliseconds response_wait{250};
    std::string socket_path;
    // Extra commands (the simulator's test hooks). Return nullopt for an
    // unknown command; otherwise the result object or an error.
    struct Extra {
        bool ok{true};
        json::Value result;
        std::string code;
        std::string message;
    };
    std::function<std::optional<Extra>(const std::string& cmd, const json::Value& request)> extra;
    std::vector<std::string> extra_commands;   // listed in hello.capabilities
};

class Protocol final : public RequestHandler {
public:
    Protocol(LiveController& controller, ProtocolOptions options = {});

    // Unique per process (128 random bits as 32 hex characters): lets a
    // client tell a restarted engine from the same one - ticket ids start
    // at 1 again in a new process.
    [[nodiscard]] const std::string& instance_id() const noexcept { return instance_id_; }

    // Where deferred answers go (ControlServer::complete).
    void set_completer(std::function<void(ClientId, const std::string&)> completer)
    {
        completer_ = std::move(completer);
    }

    std::optional<std::string> handle_request(ClientId client, const std::string& line) override;
    void client_closed(ClientId client) override;

    // Answers waiting requests whose ticket became terminal or whose wait
    // expired. Call after LiveController::tick().
    void tick(Clock::time_point now = Clock::now());

    // Shutdown: answers every waiting request now (tickets are cancelled
    // by LiveController::shutdown() first).
    void flush_waiters();

    [[nodiscard]] bool waiting() const noexcept { return !waiters_.empty(); }

    // The ticket object of a response (also used by tests).
    [[nodiscard]] json::Value ticket_object(std::uint64_t id);

private:
    struct Waiter {
        ClientId client;
        json::Value id;
        std::uint64_t ticket;
        Clock::time_point deadline;
    };

    json::Value hello() const;
    json::Value status();
    json::Value parameters();
    void identity_fields(json::Value& r) const;

    LiveController& ctl_;
    ProtocolOptions options_;
    std::function<void(ClientId, const std::string&)> completer_;
    std::vector<Waiter> waiters_;
    std::string instance_id_;
};

// Response helpers.
[[nodiscard]] std::string ok_response(const json::Value& id, json::Value result);
[[nodiscard]] std::string error_response(const json::Value& id, const std::string& code,
                                         const std::string& message,
                                         const std::vector<std::string>& params = {});

} // namespace ciayn::control
