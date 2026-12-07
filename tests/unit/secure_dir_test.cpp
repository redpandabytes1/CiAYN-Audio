// SPDX-License-Identifier: GPL-3.0-or-later
// Secure control-socket location, stable lock inode, stale-socket recovery
// and concurrent startup. Everything happens in a private temporary tree
// created with mkdtemp and removed at the end.

#include <ciayn/control/secure_dir.hpp>

#include "test_check.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

using ciayn::control::ControlEndpoint;
using ciayn::control::EndpointError;
using ciayn::control::Fd;
using ciayn::control::Identity;
using ciayn::test::check;

std::string base;

std::string mk(const std::string& rel, mode_t mode)
{
    const std::string p = base + "/" + rel;
    ::mkdir(p.c_str(), 0700);
    ::chmod(p.c_str(), mode);
    return p;
}

mode_t mode_of(const std::string& p)
{
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 ? (st.st_mode & 07777) : 0;
}

std::uint64_t inode_of(const std::string& p)
{
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 ? st.st_ino : 0;
}

bool exists(const std::string& p)
{
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0;
}

bool is_socket(const std::string& p)
{
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

bool can_connect(const std::string& p)
{
    Fd s(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, p.c_str(), sizeof a.sun_path - 1);
    return ::connect(s.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
}

EndpointError open_at(const std::string& path, ControlEndpoint& ep, bool create = false,
                      Identity id = Identity::current())
{
    std::string msg;
    const auto e = ep.open(path, create, id, msg);
    if (e != EndpointError::none)
        std::cout << "    (" << to_string(e) << ": " << msg << ")\n";
    return e;
}

void accepted_paths()
{
    const std::string dir = mk("ok", 0700);
    ControlEndpoint ep;
    check(open_at(dir + "/ctl.sock", ep) == EndpointError::none && ep.is_open(),
          "user-owned 0700 directory inside sticky /tmp is accepted");
    check(is_socket(dir + "/ctl.sock") && mode_of(dir + "/ctl.sock") == 0600,
          "socket created with mode 0600");
    check(exists(dir + "/ctl.sock.lock") && mode_of(dir + "/ctl.sock.lock") == 0600,
          "lock file created with mode 0600");
    check(mode_of(dir) == 0700, "directory mode 0700");
    check(can_connect(dir + "/ctl.sock"), "socket bound through /proc/self/fd is reachable by path");
    const auto ino = inode_of(dir + "/ctl.sock.lock");
    check(ino == ep.lock_inode(), "endpoint reports the locked inode");
    ep.close();
    check(!exists(dir + "/ctl.sock"), "clean shutdown removes the socket");
    check(exists(dir + "/ctl.sock.lock") && inode_of(dir + "/ctl.sock.lock") == ino,
          "clean shutdown keeps the lock file with the same inode");

    ControlEndpoint again;
    check(open_at(dir + "/ctl.sock", again) == EndpointError::none
              && inode_of(dir + "/ctl.sock.lock") == ino,
          "restart reuses the same lock inode");
    again.close();

    const std::string sticky = mk("sticky", 01777);
    const std::string priv = sticky + "/priv";
    ::mkdir(priv.c_str(), 0700);
    ControlEndpoint s;
    check(open_at(priv + "/c.sock", s) == EndpointError::none,
          "private directory inside a sticky world-writable directory is accepted");
    s.close();

    // Default-mode creation of the leaf directory.
    const std::string runtime = mk("runtime", 0700);
    ControlEndpoint d;
    check(open_at(runtime + "/ciayn-audio/control.sock", d, true) == EndpointError::none
              && mode_of(runtime + "/ciayn-audio") == 0700,
          "default mode creates the ciayn-audio directory with mode 0700");
    d.close();

    ::setenv("XDG_RUNTIME_DIR", (runtime + "//").c_str(), 1);
    check(ciayn::control::default_socket_path() == runtime + "/ciayn-audio/control.sock",
          "default path is $XDG_RUNTIME_DIR/ciayn-audio/control.sock");
    ::setenv("XDG_RUNTIME_DIR", "relative/dir", 1);
    check(ciayn::control::default_socket_path().empty(), "relative XDG_RUNTIME_DIR disables control");
    ::unsetenv("XDG_RUNTIME_DIR");
    check(ciayn::control::default_socket_path().empty(), "unset XDG_RUNTIME_DIR disables control");
}

void rejected_paths()
{
    ControlEndpoint ep;
    const std::string ok = base + "/ok";

    const std::string link = base + "/link";
    static_cast<void>(::symlink(ok.c_str(), link.c_str()));
    check(open_at(link + "/x.sock", ep) == EndpointError::insecure_path,
          "symlinked final directory rejected");
    check(open_at(link + "/deeper/x.sock", ep) == EndpointError::insecure_path,
          "symlink in an ancestor rejected");

    const std::string gw = mk("gw", 0770);
    check(open_at(gw + "/x.sock", ep) == EndpointError::insecure_path,
          "group-writable directory rejected");
    const std::string ow = mk("ow", 0705);
    check(open_at(ow + "/x.sock", ep) == EndpointError::insecure_path,
          "directory readable by others rejected (0700 required)");

    const std::string ww = mk("ww", 0777);
    const std::string inner = ww + "/priv";
    ::mkdir(inner.c_str(), 0700);
    check(open_at(inner + "/x.sock", ep) == EndpointError::insecure_path,
          "world-writable non-sticky ancestor rejected");

    const Identity other{::geteuid() + 1};
    check(open_at(ok + "/x.sock", ep, false, other) == EndpointError::insecure_path,
          "directory owned by another user rejected (injected identity)");

    check(open_at("/tmp/ciayn-never.sock", ep) == EndpointError::insecure_path,
          "/tmp itself rejected");
    check(open_at("/var/tmp/ciayn-never.sock", ep) == EndpointError::insecure_path,
          "/var/tmp itself rejected");
    check(!exists("/tmp/ciayn-never.sock.lock"), "nothing created in /tmp");

    check(open_at(base + "/nope/x.sock", ep) == EndpointError::missing,
          "missing parent directory rejected (never created in manual mode)");
    check(!exists(base + "/nope"), "manual mode created no directory");

    check(open_at("relative/x.sock", ep) == EndpointError::invalid_path, "relative path rejected");
    check(open_at(ok + "/../ok/x.sock", ep) == EndpointError::invalid_path, "'..' rejected");
    check(open_at(ok + "/./x.sock", ep) == EndpointError::invalid_path, "'.' rejected");
    check(open_at(ok + "/", ep) == EndpointError::invalid_path, "empty name rejected");
    check(open_at(ok + "/" + std::string(65, 'n'), ep) == EndpointError::invalid_path,
          "name over 64 bytes rejected");

    // A non-socket file at the socket name is never removed.
    const std::string f = ok + "/file.sock";
    { const Fd fd(::open(f.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600)); }
    check(open_at(f, ep) == EndpointError::foreign_file && exists(f) && !is_socket(f),
          "regular file at the socket name rejected and left untouched");

    // Lock file problems.
    const std::string l1 = mk("l1", 0700);
    const std::string target = l1 + "/target";
    { const Fd fd(::open(target.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600)); }
    static_cast<void>(::symlink(target.c_str(), (l1 + "/s.sock.lock").c_str()));
    check(open_at(l1 + "/s.sock", ep) == EndpointError::insecure_path, "symlinked lock file rejected");

    const std::string l2 = mk("l2", 0700);
    { const Fd fd(::open((l2 + "/s.sock.lock").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644)); }
    ::chmod((l2 + "/s.sock.lock").c_str(), 0644);
    check(open_at(l2 + "/s.sock", ep) == EndpointError::insecure_path,
          "lock file with mode 0644 rejected");

    const std::string l3 = mk("l3", 0700);
    { const Fd fd(::open((l3 + "/s.sock.lock").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600)); }
    static_cast<void>(::link((l3 + "/s.sock.lock").c_str(), (l3 + "/extra").c_str()));
    check(open_at(l3 + "/s.sock", ep) == EndpointError::insecure_path,
          "lock file with nlink > 1 rejected");

    const std::string l4 = mk("l4", 0700);
    ::mkdir((l4 + "/s.sock.lock").c_str(), 0700);
    check(open_at(l4 + "/s.sock", ep) != EndpointError::none, "lock name that is a directory rejected");
}

// Child: wait for the barrier, try to open; exit 0 after holding it
// `hold_ms`, 3 if in use, 2 on any other error.
[[noreturn]] void child_open(const std::string& path, int barrier_fd, int hold_ms)
{
    char c;
    if (barrier_fd >= 0)
        static_cast<void>(::read(barrier_fd, &c, 1));   // returns 0 when the parent closes
    ControlEndpoint ep;
    std::string msg;
    const auto e = ep.open(path, false, Identity::current(), msg);
    if (e == EndpointError::in_use)
        ::_exit(3);
    if (e != EndpointError::none)
        ::_exit(2);
    ::usleep(static_cast<useconds_t>(hold_ms) * 1000);
    ep.close();
    ::_exit(0);
}

void concurrent_startup()
{
    const std::string dir = mk("race", 0700);
    const std::string path = dir + "/r.sock";
    std::uint64_t ino = 0;
    int good_rounds = 0;
    bool inode_stable = true;
    for (int round = 0; round < 50; ++round) {
        int fds[2];
        if (::pipe2(fds, O_CLOEXEC) != 0)
            break;
        std::vector<pid_t> kids;
        for (int k = 0; k < 4; ++k) {
            const pid_t pid = ::fork();
            if (pid == 0) {
                ::close(fds[1]);
                child_open(path, fds[0], 60);
            }
            kids.push_back(pid);
        }
        ::close(fds[0]);
        ::close(fds[1]);   // releases all four at once
        int winners = 0;
        int busy = 0;
        for (const pid_t pid : kids) {
            int status = 0;
            ::waitpid(pid, &status, 0);
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            winners += code == 0 ? 1 : 0;
            busy += code == 3 ? 1 : 0;
        }
        if (winners == 1 && busy == 3)
            ++good_rounds;
        const auto now = inode_of(dir + "/r.sock.lock");
        if (ino == 0)
            ino = now;
        inode_stable = inode_stable && now == ino && now != 0;
    }
    std::cout << "    concurrent startup: " << good_rounds << "/50 rounds with exactly one owner\n";
    check(good_rounds == 50, "concurrent startup: 50 rounds x 4 processes, exactly one binds, "
                             "the others report 'in use'");
    check(inode_stable, "concurrent startup: the lock inode never changes");
    check(!exists(path), "concurrent startup: no socket left after every owner exited cleanly");
}

void stale_recovery()
{
    const std::string dir = mk("stale", 0700);
    const std::string path = dir + "/s.sock";
    const pid_t pid = ::fork();
    if (pid == 0) {
        ControlEndpoint ep;
        std::string msg;
        if (ep.open(path, false, Identity::current(), msg) != EndpointError::none)
            ::_exit(2);
        ::raise(SIGKILL);   // dies without any cleanup
        ::_exit(1);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "holder killed with SIGKILL");
    const auto ino = inode_of(dir + "/s.sock.lock");
    check(is_socket(path) && !can_connect(path), "stale socket left behind, refuses connections");

    ControlEndpoint ep;
    check(open_at(path, ep) == EndpointError::none && can_connect(path),
          "restart replaces the stale socket and serves again");
    check(inode_of(dir + "/s.sock.lock") == ino, "stale recovery keeps the lock inode");

    // While held, a second opener in another process reports in_use and
    // leaves the live socket alone.
    const pid_t p2 = ::fork();
    if (p2 == 0)
        child_open(path, -1, 0);
    ::waitpid(p2, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 3 && can_connect(path),
          "second instance gets 'in use' and does not touch the live socket");
    ep.close();
}

} // namespace

int main()
{
    char tmpl[] = "/tmp/ciayn-secure-dir-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr) {
        std::cerr << "mkdtemp failed\n";
        return 1;
    }
    base = tmpl;
    accepted_paths();
    rejected_paths();
    concurrent_startup();
    stale_recovery();

    // Remove this test's own temporary tree (make it writable first).
    std::error_code ec;
    for (const auto& e : std::filesystem::recursive_directory_iterator(base, ec))
        if (e.is_directory(ec) && !e.is_symlink(ec))
            std::filesystem::permissions(e.path(), std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::add, ec);
    std::filesystem::remove_all(base, ec);
    return ciayn::test::finish("secure endpoint");
}
