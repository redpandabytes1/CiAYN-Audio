// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Local control server: AF_UNIX stream socket, newline-delimited requests.
// Runs entirely on the control thread through an EventLoop; never blocks.
//
// - At most max_clients connections; a further client receives one
//   "busy" error line and is closed.
// - Peer credentials (SO_PEERCRED) must match the expected uid.
// - A request line is at most max_line bytes (without the newline); a longer
//   one gets a bad_request error and the connection is closed.
// - Per-client FIFO: a client's next request is not handled until the
//   previous one has been answered (immediately or via complete()).
// - A client whose unsent output exceeds max_output bytes is dropped.
// - A client idle for idle_timeout (no request pending) is closed.

#include <ciayn/control/event_loop.hpp>
#include <ciayn/control/secure_dir.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>

namespace ciayn::control {

using ClientId = std::uint64_t;

class RequestHandler {
public:
    virtual ~RequestHandler() = default;

    // Handles one request line (without the newline). Return the response
    // line (without newline) to answer now, or std::nullopt to answer later
    // with ControlServer::complete(client, ...).
    virtual std::optional<std::string> handle_request(ClientId client, const std::string& line) = 0;

    // The client went away. A deferred request it had is dropped by the
    // server; the handler must not complete() it any more (it may, it is
    // ignored).
    virtual void client_closed(ClientId client) = 0;
};

struct ServerLimits {
    std::size_t max_clients{8};
    std::size_t max_line{16 * 1024};
    std::size_t max_output{64 * 1024};
    std::chrono::milliseconds idle_timeout{60'000};
};

struct ServerStats {
    std::uint64_t accepted{0};
    std::uint64_t refused_full{0};
    std::uint64_t refused_uid{0};
    std::uint64_t oversized{0};
    std::uint64_t dropped_slow{0};
    std::uint64_t idle_closed{0};
    std::uint64_t requests{0};
};

class ControlServer {
public:
    ControlServer(EventLoop& loop, RequestHandler& handler, ServerLimits limits = {});
    ~ControlServer();
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    // Starts serving an open endpoint (the server takes ownership).
    void start(ControlEndpoint endpoint, uid_t expected_uid);

    // Answers a deferred request. Ignored if the client is gone.
    void complete(ClientId client, const std::string& response);

    // Periodic housekeeping (idle timeouts). Call from a timer.
    void tick(Clock::time_point now);

    // Shutdown: stop accepting, try once to flush pending output, close
    // every client, close the listening socket and remove it, release the
    // lock (the lock file stays).
    void stop();

    [[nodiscard]] bool running() const noexcept { return endpoint_.is_open(); }
    [[nodiscard]] std::size_t client_count() const noexcept { return clients_.size(); }
    [[nodiscard]] const ServerStats& stats() const noexcept { return stats_; }
    [[nodiscard]] const ControlEndpoint& endpoint() const noexcept { return endpoint_; }

private:
    struct Client {
        Fd fd;
        EventLoop::Source* source{nullptr};
        std::string in;
        std::string out;
        bool awaiting{false};       // a deferred request is outstanding
        bool closing{false};        // close once output is flushed
        Clock::time_point last_activity;
    };

    void on_accept();
    void on_client(ClientId id, std::uint32_t events);
    void process_lines(ClientId id);
    void send(Client& c, const std::string& line);
    bool flush(Client& c);          // false: fatal error
    void update_mask(Client& c);
    void close_client(ClientId id, bool notify = true);

    EventLoop& loop_;
    RequestHandler& handler_;
    ServerLimits limits_;
    ControlEndpoint endpoint_;
    EventLoop::Source* listen_source_{nullptr};
    uid_t expected_uid_{0};
    std::map<ClientId, Client> clients_;
    ClientId next_id_{1};
    ServerStats stats_;
};

} // namespace ciayn::control
