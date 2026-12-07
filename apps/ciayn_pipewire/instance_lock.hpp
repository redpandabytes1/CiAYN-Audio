// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Single-instance protection for `ciayn-audio --smart` (Milestone 13).
//
// Two smart filters would share node names, link group and filter name, and
// WirePlumber's routing would become undefined. A non-blocking flock() on a
// per-user runtime file prevents that. The kernel releases the lock when the
// process exits or crashes, so a restart after a crash is never blocked.

#include <string>

namespace ciayn::app {

class InstanceLock {
public:
    /// Exit status used when another smart-filter instance holds the lock.
    /// The systemd units use RestartPreventExitStatus= with this value.
    static constexpr int kAlreadyRunningExitCode = 3;

    InstanceLock() = default;
    ~InstanceLock();
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;

    enum class Result { acquired, held_elsewhere, error };

    /// Tries to take the lock without blocking.
    Result acquire();

    const std::string& path() const noexcept { return path_; }

private:
    int fd_{-1};
    std::string path_;
};

/// $XDG_RUNTIME_DIR/ciayn-audio-smart.lock, or /tmp/ciayn-audio-smart-<uid>.lock.
std::string smart_lock_path();

} // namespace ciayn::app
