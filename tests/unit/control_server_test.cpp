// SPDX-License-Identifier: GPL-3.0-or-later
// ControlServer on a PollLoop with real AF_UNIX clients (single thread):
// framing, partial reads, oversized lines, client limit, peer uid check,
// per-client FIFO with deferred answers, idle timeout, slow-reader drop
// and shutdown (socket removed, lock file kept).

#include <ciayn/control/control_server.hpp>

#include "test_check.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::test::check;

struct TestHandler : RequestHandler {
    std::vector<std::pair<ClientId, std::string>> seen;
    std::vector<ClientId> closed;
    bool defer{false};
    std::size_t reply_size{0};   // pad replies (slow-reader test)

    std::optional<std::string> handle_request(ClientId c, const std::string& line) override
    {
        seen.emplace_back(c, line);
        if (defer)
            return std::nullopt;
        std::string r = "echo:" + line;
        if (reply_size > r.size())
            r += std::string(reply_size - r.size(), 'x');
        return r;
    }
    void client_closed(ClientId c) override { closed.push_back(c); }
};

struct Client {
    Fd fd;
    std::string in;

    explicit Client(const std::string& path)
    {
        fd.reset(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
        static_cast<void>(::connect(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a));
    }
    void write(const std::string& s) const
    {
        std::size_t off = 0;
        while (off < s.size()) {
            const ssize_t n = ::send(fd.get(), s.data() + off, s.size() - off, MSG_NOSIGNAL);
            if (n <= 0)
                return;
            off += static_cast<std::size_t>(n);
        }
    }
    // Reads what is available; returns false on EOF / error.
    bool read_some()
    {
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd.get(), buf, sizeof buf, 0);
            if (n > 0) {
                in.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            if (n == 0)
                return false;
#if EAGAIN == EWOULDBLOCK
            return errno == EAGAIN;
#else
            return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
        }
    }
    std::vector<std::string> lines() const
    {
        std::vector<std::string> out;
        std::size_t pos = 0;
        for (std::size_t nl; (nl = in.find('\n', pos)) != std::string::npos; pos = nl + 1)
            out.push_back(in.substr(pos, nl - pos));
        return out;
    }
};

// Pumps the loop until `done` or ~2 s.
bool pump(PollLoop& loop, const std::function<bool()>& done)
{
    for (int i = 0; i < 400; ++i) {
        if (done())
            return true;
        loop.run_once(5);
    }
    return done();
}

struct Fixture {
    std::string dir;
    std::string path;
    PollLoop loop;
    TestHandler handler;
    ControlServer server;

    Fixture(const std::string& base, const char* name, ServerLimits limits = {},
            uid_t uid = ::geteuid())
        : server(loop, handler, limits)
    {
        dir = base + "/" + name;
        ::mkdir(dir.c_str(), 0700);
        path = dir + "/c.sock";
        ControlEndpoint ep;
        std::string msg;
        if (ep.open(path, false, Identity::current(), msg) != EndpointError::none)
            std::cerr << "endpoint: " << msg << '\n';
        server.start(std::move(ep), uid);
    }
};

void basic(const std::string& base)
{
    Fixture f(base, "basic");
    Client c(f.path);
    c.write("{\"a\":1}\n\n  \nsecond\r\n");
    check(pump(f.loop, [&] { c.read_some(); return c.lines().size() == 2; }),
          "two requests answered (blank lines ignored, CRLF accepted)");
    const auto l = c.lines();
    check(l.size() == 2 && l[0] == "echo:{\"a\":1}" && l[1] == "echo:second",
          "responses in request order");

    // Partial reads: one request split over several writes.
    Client p(f.path);
    p.write("par");
    pump(f.loop, [&] { return f.server.client_count() == 2; });
    f.loop.run_once(20);
    p.write("tial");
    f.loop.run_once(20);
    check(p.lines().empty(), "no answer before the newline arrives");
    p.write("\n");
    check(pump(f.loop, [&] { p.read_some(); return p.lines().size() == 1; })
              && p.lines()[0] == "echo:partial",
          "request split over three writes is reassembled");
}

void oversized(const std::string& base)
{
    Fixture f(base, "big");
    Client c(f.path);
    c.write(std::string(16 * 1024, 'a') + "\n");
    check(pump(f.loop, [&] { c.read_some(); return c.lines().size() == 1; })
              && c.lines()[0] == "echo:" + std::string(16 * 1024, 'a'),
          "16 KiB request accepted");

    Client b(f.path);
    b.write(std::string(16 * 1024 + 1, 'b') + "\n");
    bool eof = false;
    pump(f.loop, [&] { eof = !b.read_some(); return eof; });
    check(eof && b.lines().size() == 1 && b.lines()[0].find("\"bad_request\"") != std::string::npos,
          "16 KiB + 1 request: bad_request error, then the connection is closed");

    Client n(f.path);
    n.write(std::string(40 * 1024, 'n'));   // no newline at all
    eof = false;
    pump(f.loop, [&] { eof = !n.read_some(); return eof; });
    check(eof && f.server.stats().oversized == 2, "unterminated over-long input is rejected too");
}

void client_limit(const std::string& base)
{
    Fixture f(base, "limit");
    std::vector<std::unique_ptr<Client>> cs;
    for (int i = 0; i < 8; ++i)
        cs.push_back(std::make_unique<Client>(f.path));
    pump(f.loop, [&] { return f.server.client_count() == 8; });
    Client ninth(f.path);
    bool eof = false;
    pump(f.loop, [&] { eof = !ninth.read_some(); return eof; });
    check(f.server.client_count() == 8 && eof && ninth.lines().size() == 1
              && ninth.lines()[0].find("too many clients") != std::string::npos,
          "9th client gets 'busy: too many clients' and is closed; 8 stay connected");
    cs.pop_back();
    pump(f.loop, [&] { return f.server.client_count() == 7; });
    Client again(f.path);
    again.write("x\n");
    check(pump(f.loop, [&] { again.read_some(); return again.lines().size() == 1; }),
          "a slot freed by a disconnect is usable again");
}

void wrong_uid(const std::string& base)
{
    Fixture f(base, "uid", {}, ::geteuid() + 1);   // inject a different expected uid
    Client c(f.path);
    c.write("hello\n");
    bool eof = false;
    pump(f.loop, [&] { eof = !c.read_some(); return eof; });
    check(eof && c.lines().empty() && f.handler.seen.empty() && f.server.stats().refused_uid == 1,
          "peer with a different uid is closed without handling anything");
}

void fifo_deferred(const std::string& base)
{
    Fixture f(base, "fifo");
    f.handler.defer = true;
    Client c(f.path);
    c.write("one\ntwo\nthree\n");
    pump(f.loop, [&] { return !f.handler.seen.empty(); });
    for (int i = 0; i < 10; ++i)
        f.loop.run_once(5);
    check(f.handler.seen.size() == 1 && f.handler.seen[0].second == "one",
          "deferred request holds the client's FIFO (2nd not handled yet)");
    const ClientId id = f.handler.seen[0].first;

    Client other(f.path);
    other.write("independent\n");
    pump(f.loop, [&] { return f.handler.seen.size() == 2; });
    check(f.handler.seen.size() == 2 && f.handler.seen[1].second == "independent",
          "another client is served while the first waits");

    f.server.complete(id, "r1");
    pump(f.loop, [&] { return f.handler.seen.size() == 3; });
    check(f.handler.seen.size() == 3 && f.handler.seen[2].second == "two",
          "completing the answer releases exactly the next request");
    f.server.complete(id, "r2");
    pump(f.loop, [&] { return f.handler.seen.size() == 4; });
    f.server.complete(id, "r3");
    check(pump(f.loop, [&] { c.read_some(); return c.lines().size() == 3; }),
          "all three answers delivered");
    const auto l = c.lines();
    check(l.size() == 3 && l[0] == "r1" && l[1] == "r2" && l[2] == "r3", "answers in FIFO order");

    // Disconnect while a request is deferred: handler is told; late complete is ignored.
    Client gone(f.path);
    gone.write("late\n");
    pump(f.loop, [&] { return f.handler.seen.back().second == "late"; });
    const ClientId gid = f.handler.seen.back().first;
    gone.fd.reset();
    pump(f.loop, [&] {
        return std::find(f.handler.closed.begin(), f.handler.closed.end(), gid)
            != f.handler.closed.end();
    });
    f.server.complete(gid, "nobody");
    check(std::find(f.handler.closed.begin(), f.handler.closed.end(), gid) != f.handler.closed.end(),
          "disconnect with a deferred request is reported; a late complete() is ignored");
}

void idle_and_slow(const std::string& base)
{
    ServerLimits lim;
    lim.idle_timeout = std::chrono::milliseconds(100);
    Fixture f(base, "idle", lim);
    Client c(f.path);
    pump(f.loop, [&] { return f.server.client_count() == 1; });
    f.server.tick(Clock::now());
    check(f.server.client_count() == 1, "fresh client is not idle");
    f.server.tick(Clock::now() + std::chrono::milliseconds(150));
    check(f.server.client_count() == 0 && f.server.stats().idle_closed == 1,
          "client idle beyond the timeout is closed");

    ServerLimits small;
    small.max_output = 64 * 1024;
    Fixture s(base, "slow", small);
    s.handler.reply_size = 8 * 1024;
    Client slow(s.path);
    int rcvbuf = 4096;
    ::setsockopt(slow.fd.get(), SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    std::string many;
    for (int i = 0; i < 200; ++i)
        many += "r\n";
    slow.write(many);   // never reads the answers
    pump(s.loop, [&] { return s.server.stats().dropped_slow == 1; });
    check(s.server.stats().dropped_slow == 1 && s.server.client_count() == 0,
          "client that does not read its answers is dropped above 64 KiB of output");
}

void shutdown(const std::string& base)
{
    Fixture f(base, "stop");
    Client c(f.path);
    pump(f.loop, [&] { return f.server.client_count() == 1; });
    struct stat st{};
    const std::string lock = f.dir + "/c.sock.lock";
    ::stat(lock.c_str(), &st);
    const auto ino = st.st_ino;
    f.server.stop();
    bool eof = !c.read_some();
    check(eof && f.server.client_count() == 0, "stop() closes every client");
    check(::lstat(f.path.c_str(), &st) != 0, "stop() removes the socket");
    check(::lstat(lock.c_str(), &st) == 0 && st.st_ino == ino, "stop() keeps the lock file (same inode)");
    check(!f.server.running(), "server reports not running");
}

} // namespace

int main()
{
    char tmpl[] = "/tmp/ciayn-server-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr)
        return 1;
    const std::string base = tmpl;
    basic(base);
    oversized(base);
    client_limit(base);
    wrong_uid(base);
    fifo_deferred(base);
    idle_and_slow(base);
    shutdown(base);
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    return ciayn::test::finish("control server");
}
