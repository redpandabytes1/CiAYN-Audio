// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Secure location, single-instance lock and listening socket of the control
// endpoint (POSIX / Linux).
//
// Policy (both the default and a manual --control-socket path):
//   * absolute path, no "." / ".." / empty components, no symlink anywhere
//     (each component is opened with O_PATH|O_DIRECTORY|O_NOFOLLOW, starting
//     at "/");
//   * every ancestor is owned by root or the effective user, and is not
//     group/other-writable unless it is sticky AND the next component is
//     owned by the effective user (e.g. a private directory inside /tmp);
//   * the final directory is a real directory owned by the effective user
//     with (mode & 0077) == 0. So /tmp, /var/tmp or any shared directory is
//     always rejected.
// After validation every operation is relative to the directory fd; the
// path string is never resolved again. The socket is bound through
// /proc/self/fd/<dirfd>/<name>.
//
// Locking: "<name>.lock" in the same directory is an flock(LOCK_EX|LOCK_NB)
// lock whose file is NEVER unlinked, so its inode is stable for the lifetime
// of the directory and two processes can never hold locks on different
// inodes. Only the socket is unlinked: when stale (while holding the lock)
// and at shutdown (before the lock is released).

#include <cstdint>
#include <string>
#include <sys/types.h>

namespace ciayn::control {

// Owning file descriptor.
class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(Fd&& o) noexcept : fd_(o.release()) {}
    Fd& operator=(Fd&& o) noexcept
    {
        if (this != &o) {
            reset();
            fd_ = o.release();
        }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    int release() noexcept
    {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }
    void reset(int fd = -1) noexcept;

private:
    int fd_{-1};
};

// Whose files count as "ours". Tests inject a different uid to simulate a
// foreign owner; production uses geteuid().
struct Identity {
    uid_t euid;
    static Identity current() noexcept;
};

enum class EndpointError {
    none,
    invalid_path,     // malformed (relative, "..", too long, bad name)
    insecure_path,    // symlink, wrong owner, unsafe permissions, not a directory
    missing,          // parent directory does not exist (manual mode never creates it)
    in_use,           // another live process holds the lock
    foreign_file,     // something that is not our stale socket occupies the name
    system,           // unexpected syscall failure
};

[[nodiscard]] const char* to_string(EndpointError e) noexcept;

// Opens and validates `dir_path` (see the policy above). With create_leaf,
// a missing final component is created with mode 0700 (its parent must pass
// the ancestor rules); this is only used for $XDG_RUNTIME_DIR/ciayn-audio.
[[nodiscard]]
EndpointError open_secure_dir(const std::string& dir_path, bool create_leaf,
                              const Identity& id, Fd& out, std::string& message);

// A bound, listening control socket plus its lock.
class ControlEndpoint {
public:
    ControlEndpoint() = default;
    ~ControlEndpoint() { close(); }
    ControlEndpoint(ControlEndpoint&&) noexcept = default;
    ControlEndpoint& operator=(ControlEndpoint&&) noexcept = default;
    ControlEndpoint(const ControlEndpoint&) = delete;
    ControlEndpoint& operator=(const ControlEndpoint&) = delete;

    // `socket_path` = "<validated dir>/<name>". Steps (relative to the
    // directory fd): open/verify the lock file (regular, ours, 0600,
    // nlink 1) -> flock (in_use if held) -> re-check the name still refers
    // to the locked inode -> remove a stale socket (only an S_ISSOCK owned
    // by us) -> bind (umask 0177) + chmod 0600 + verify -> listen.
    [[nodiscard]]
    EndpointError open(const std::string& socket_path, bool create_dir,
                       const Identity& id, std::string& message);

    // Shutdown: close the listening socket, unlink the socket while still
    // holding the lock, then release the lock. The lock file stays.
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept { return listen_.valid(); }
    [[nodiscard]] int listen_fd() const noexcept { return listen_.get(); }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] const std::string& lock_name() const noexcept { return lock_name_; }
    [[nodiscard]] std::uint64_t lock_inode() const noexcept { return lock_inode_; }

private:
    Fd dir_;
    Fd lock_;
    Fd listen_;
    std::string name_;
    std::string lock_name_;
    std::string path_;
    std::uint64_t lock_inode_{0};
};

// Splits "/a/b/name" into "/a/b" and "name". False if the name part is
// empty, ".", "..", longer than 64 bytes or the path is not absolute.
[[nodiscard]]
bool split_socket_path(const std::string& path, std::string& dir, std::string& name);

// Default endpoint: $XDG_RUNTIME_DIR/ciayn-audio/control.sock, or empty if
// XDG_RUNTIME_DIR is unset or not absolute.
[[nodiscard]]
std::string default_socket_path();

} // namespace ciayn::control
