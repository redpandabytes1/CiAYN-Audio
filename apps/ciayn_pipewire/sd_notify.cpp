// SPDX-License-Identifier: GPL-3.0-or-later
#include "sd_notify.hpp"

#include <cstdlib>
#include <cstring>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace ciayn::app {

bool sd_notify_to(const std::string& socket_name, const std::string& state)
{
    if (socket_name.size() < 2 || (socket_name[0] != '/' && socket_name[0] != '@'))
        return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socket_name.size() >= sizeof(addr.sun_path))
        return false;
    std::memcpy(addr.sun_path, socket_name.data(), socket_name.size());
    if (socket_name[0] == '@')
        addr.sun_path[0] = '\0';   // abstract namespace
    const auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + socket_name.size());

    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    const ssize_t sent = ::sendto(fd, state.data(), state.size(), MSG_NOSIGNAL,
                                  reinterpret_cast<const sockaddr*>(&addr), len);
    ::close(fd);
    return sent == static_cast<ssize_t>(state.size());
}

bool sd_notify(const std::string& state)
{
    const char* socket_name = std::getenv("NOTIFY_SOCKET");
    return socket_name != nullptr && sd_notify_to(socket_name, state);
}

std::uint64_t watchdog_usec()
{
    const char* usec = std::getenv("WATCHDOG_USEC");
    if (usec == nullptr)
        return 0;
    if (const char* pid = std::getenv("WATCHDOG_PID");
        pid != nullptr && std::strtoll(pid, nullptr, 10) != static_cast<long long>(getpid()))
        return 0;
    return std::strtoull(usec, nullptr, 10);
}

} // namespace ciayn::app
