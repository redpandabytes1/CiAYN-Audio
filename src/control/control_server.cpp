// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/control_server.hpp>

#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace ciayn::control {

namespace {

// EAGAIN and EWOULDBLOCK are the same value on Linux, but not everywhere.
bool would_block(int e) noexcept
{
#if EAGAIN == EWOULDBLOCK
    return e == EAGAIN;
#else
    return e == EAGAIN || e == EWOULDBLOCK;
#endif
}


const char* const too_many_clients =
    R"({"v":1,"id":null,"ok":false,"error":{"code":"busy","message":"too many clients"}})" "\n";
const char* const line_too_long =
    R"({"v":1,"id":null,"ok":false,"error":{"code":"bad_request","message":"request line too long"}})";

} // namespace

ControlServer::ControlServer(EventLoop& loop, RequestHandler& handler, ServerLimits limits)
    : loop_(loop), handler_(handler), limits_(limits)
{
}

ControlServer::~ControlServer()
{
    stop();
}

void ControlServer::start(ControlEndpoint endpoint, uid_t expected_uid)
{
    stop();
    endpoint_ = std::move(endpoint);
    expected_uid_ = expected_uid;
    if (endpoint_.is_open())
        listen_source_ = loop_.add_io(endpoint_.listen_fd(), io_in,
                                      [this](std::uint32_t) { on_accept(); });
}

void ControlServer::on_accept()
{
    for (;;) {
        Fd fd(::accept4(endpoint_.listen_fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!fd.valid())
            return;   // EAGAIN or a transient error; the loop calls again

        ucred cred{};
        socklen_t len = sizeof cred;
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0
            || cred.uid != expected_uid_) {
            ++stats_.refused_uid;
            continue;   // closed without a word
        }
        if (clients_.size() >= limits_.max_clients) {
            ++stats_.refused_full;
            [[maybe_unused]] const auto n =
                ::send(fd.get(), too_many_clients, std::char_traits<char>::length(too_many_clients),
                       MSG_NOSIGNAL | MSG_DONTWAIT);
            continue;
        }
        ++stats_.accepted;
        const ClientId id = next_id_++;
        Client& c = clients_[id];
        c.fd = std::move(fd);
        c.last_activity = Clock::now();
        c.source = loop_.add_io(c.fd.get(), io_in,
                                [this, id](std::uint32_t ev) { on_client(id, ev); });
    }
}

void ControlServer::on_client(ClientId id, std::uint32_t events)
{
    auto it = clients_.find(id);
    if (it == clients_.end())
        return;
    Client& c = it->second;

    if ((events & io_out) != 0 && !flush(c)) {
        close_client(id);
        return;
    }
    if ((events & (io_in | io_err)) != 0 && !c.closing) {
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(c.fd.get(), buf, sizeof buf, 0);
            if (n > 0) {
                c.in.append(buf, static_cast<std::size_t>(n));
                c.last_activity = Clock::now();
                if (c.in.size() > limits_.max_line + 1 && c.in.find('\n') == std::string::npos)
                    break;   // stop reading; process_lines() rejects it
                continue;
            }
            if (n == 0 || (!would_block(errno) && errno != EINTR)) {
                close_client(id);   // peer closed or error
                return;
            }
            if (errno == EINTR)
                continue;
            break;
        }
        process_lines(id);
        it = clients_.find(id);
        if (it == clients_.end())
            return;
    } else if ((events & io_err) != 0) {
        close_client(id);
        return;
    }
    Client& cc = it->second;
    if (cc.closing && cc.out.empty()) {
        close_client(id);
        return;
    }
    update_mask(cc);
}

void ControlServer::process_lines(ClientId id)
{
    for (;;) {
        auto it = clients_.find(id);
        if (it == clients_.end())
            return;
        Client& c = it->second;
        if (c.awaiting || c.closing)
            return;
        const std::size_t nl = c.in.find('\n');
        if (nl == std::string::npos) {
            if (c.in.size() > limits_.max_line) {
                ++stats_.oversized;
                c.in.clear();
                c.closing = true;
                send(c, line_too_long);   // may close the client: return at once
            }
            return;
        }
        if (nl > limits_.max_line) {
            ++stats_.oversized;
            c.in.clear();
            c.closing = true;
            send(c, line_too_long);   // may close the client: return at once
            return;
        }
        std::string line = c.in.substr(0, nl);
        c.in.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos)
            continue;   // blank line
        ++stats_.requests;
        c.awaiting = true;
        std::optional<std::string> reply = handler_.handle_request(id, line);
        it = clients_.find(id);   // the handler may not close, but be safe
        if (it == clients_.end())
            return;
        if (reply) {
            it->second.awaiting = false;
            send(it->second, *reply);
        }
        if (clients_.find(id) == clients_.end())
            return;
    }
}

void ControlServer::complete(ClientId id, const std::string& response)
{
    auto it = clients_.find(id);
    if (it == clients_.end() || !it->second.awaiting)
        return;
    it->second.awaiting = false;
    send(it->second, response);
    if (clients_.find(id) == clients_.end())
        return;
    process_lines(id);   // the next queued request of this client
    it = clients_.find(id);
    if (it != clients_.end())
        update_mask(it->second);
}

void ControlServer::send(Client& c, const std::string& line)
{
    c.out += line;
    c.out.push_back('\n');
    c.last_activity = Clock::now();
    if (!flush(c) || c.out.size() > limits_.max_output) {
        // Find the id to close (rare path).
        for (auto& [id, client] : clients_) {
            if (&client == &c) {
                if (c.out.size() > limits_.max_output)
                    ++stats_.dropped_slow;
                close_client(id);
                return;
            }
        }
        return;
    }
    update_mask(c);
}

bool ControlServer::flush(Client& c)
{
    while (!c.out.empty()) {
        const ssize_t n = ::send(c.fd.get(), c.out.data(), c.out.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            c.out.erase(0, static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && would_block(errno))
            return true;
        return false;
    }
    return true;
}

void ControlServer::update_mask(Client& c)
{
    std::uint32_t mask = 0;
    if (!c.closing && !c.awaiting)
        mask |= io_in;
    if (!c.out.empty())
        mask |= io_out;
    if (c.closing && c.out.empty())
        mask = io_in;   // only to notice hang-up; closed on the next tick
    loop_.update_io(c.source, mask);
}

void ControlServer::close_client(ClientId id, bool notify)
{
    auto it = clients_.find(id);
    if (it == clients_.end())
        return;
    loop_.remove_io(it->second.source);
    clients_.erase(it);   // closes the fd
    if (notify)
        handler_.client_closed(id);
}

void ControlServer::tick(Clock::time_point now)
{
    std::vector<ClientId> to_close;
    for (auto& [id, c] : clients_) {
        if (c.closing && c.out.empty()) {
            to_close.push_back(id);
            continue;
        }
        if (!c.awaiting && now - c.last_activity > limits_.idle_timeout) {
            ++stats_.idle_closed;
            to_close.push_back(id);
        }
    }
    for (const ClientId id : to_close)
        close_client(id);
}

void ControlServer::stop()
{
    if (listen_source_ != nullptr) {
        loop_.remove_io(listen_source_);
        listen_source_ = nullptr;
    }
    std::vector<ClientId> ids;
    for (auto& [id, c] : clients_) {
        static_cast<void>(flush(c));   // best effort, non-blocking
        ids.push_back(id);
    }
    for (const ClientId id : ids)
        close_client(id);
    endpoint_.close();   // unlinks the socket, then releases the lock
}

} // namespace ciayn::control
