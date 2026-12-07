// SPDX-License-Identifier: GPL-3.0-or-later
// sd_notify (M19): datagrams to $NOTIFY_SOCKET, path and abstract sockets.

#include "../../apps/ciayn_pipewire/sd_notify.hpp"
#include "test_check.hpp"

#include <cstdlib>
#include <cstring>
#include <string>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using ciayn::test::check;

namespace {

int bind_socket(const std::string& name)
{
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, name.data(), name.size());
    if (name[0] == '@')
        addr.sun_path[0] = '\0';
    const auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + name.size());
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::string receive(int fd)
{
    char buf[256];
    const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string();
}

} // namespace

int main()
{
    ::unsetenv("NOTIFY_SOCKET");
    check(!ciayn::app::sd_notify("READY=1"), "no NOTIFY_SOCKET: no-op (false)");

    char dir_template[] = "/tmp/ciayn-sd-notify-XXXXXX";
    const char* dir = ::mkdtemp(dir_template);
    check(dir != nullptr, "temporary directory");
    const std::string path = std::string(dir) + "/notify";
    const int fd = bind_socket(path);
    check(fd >= 0, "path socket bound");
    ::setenv("NOTIFY_SOCKET", path.c_str(), 1);
    check(ciayn::app::sd_notify("READY=1\nSTATUS=ready"), "path socket: sent");
    check(receive(fd) == "READY=1\nSTATUS=ready", "path socket: exact datagram");

    const std::string abstract = "@ciayn-sd-notify-test-" + std::to_string(::getpid());
    const int afd = bind_socket(abstract);
    check(afd >= 0, "abstract socket bound");
    ::setenv("NOTIFY_SOCKET", abstract.c_str(), 1);
    check(ciayn::app::sd_notify("WATCHDOG=1"), "abstract socket: sent");
    check(receive(afd) == "WATCHDOG=1", "abstract socket: exact datagram");

    ::setenv("NOTIFY_SOCKET", "relative/path", 1);
    check(!ciayn::app::sd_notify("READY=1"), "invalid socket name rejected");
    ::setenv("NOTIFY_SOCKET", (std::string(dir) + "/missing").c_str(), 1);
    check(!ciayn::app::sd_notify("READY=1"), "missing socket: false, no crash");

    ::unsetenv("WATCHDOG_USEC");
    check(ciayn::app::watchdog_usec() == 0, "watchdog: disabled without WATCHDOG_USEC");
    ::setenv("WATCHDOG_USEC", "3000000", 1);
    ::setenv("WATCHDOG_PID", std::to_string(::getpid()).c_str(), 1);
    check(ciayn::app::watchdog_usec() == 3000000, "watchdog: interval for this process");
    ::setenv("WATCHDOG_PID", "1", 1);
    check(ciayn::app::watchdog_usec() == 0, "watchdog: another process's interval ignored");

    ::close(fd);
    ::close(afd);
    ::unlink(path.c_str());
    ::rmdir(dir);
    return ciayn::test::finish("sd_notify");
}
