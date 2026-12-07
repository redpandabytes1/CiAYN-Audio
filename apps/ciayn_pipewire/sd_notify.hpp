// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Minimal systemd notification (M19): READY=1, WATCHDOG=1, STATUS=...,
// STOPPING=1 as one datagram to $NOTIFY_SOCKET (a path or an abstract
// "@name" socket). No libsystemd. Without NOTIFY_SOCKET every call is a
// no-op, so the engine runs the same outside systemd.

#include <cstdint>
#include <string>

namespace ciayn::app {

// Sends `state` to the socket named by NOTIFY_SOCKET. Returns false when
// the variable is unset/invalid or sending failed.
bool sd_notify(const std::string& state);

// Sends `state` to `socket` ("/path" or "@abstract").
bool sd_notify_to(const std::string& socket, const std::string& state);

// The watchdog interval requested by systemd (WATCHDOG_USEC, for this
// process per WATCHDOG_PID), in microseconds; 0 when disabled.
std::uint64_t watchdog_usec();

} // namespace ciayn::app
