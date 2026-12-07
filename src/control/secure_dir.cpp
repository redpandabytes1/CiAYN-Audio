// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/secure_dir.hpp>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace ciayn::control {

void Fd::reset(int fd) noexcept
{
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = fd;
}

Identity Identity::current() noexcept
{
    return Identity{::geteuid()};
}

const char* to_string(EndpointError e) noexcept
{
    switch (e) {
    case EndpointError::none:          return "ok";
    case EndpointError::invalid_path:  return "invalid path";
    case EndpointError::insecure_path: return "insecure path";
    case EndpointError::missing:       return "directory does not exist";
    case EndpointError::in_use:        return "control socket in use";
    case EndpointError::foreign_file:  return "name occupied by a foreign file";
    case EndpointError::system:        return "system error";
    }
    return "unknown";
}

namespace {

std::string errno_text(const char* what, const std::string& where)
{
    return std::string(what) + " '" + where + "': " + std::strerror(errno);
}

bool group_or_other_writable(mode_t m) noexcept
{
    return (m & (S_IWGRP | S_IWOTH)) != 0;
}

} // namespace

EndpointError open_secure_dir(const std::string& dir_path, bool create_leaf,
                              const Identity& id, Fd& out, std::string& message)
{
    if (dir_path.empty() || dir_path.front() != '/' || dir_path.size() > 4096) {
        message = "path must be absolute: '" + dir_path + "'";
        return EndpointError::invalid_path;
    }

    std::vector<std::string> parts;
    std::size_t i = 1;
    while (i <= dir_path.size()) {
        const std::size_t j = dir_path.find('/', i);
        const std::size_t end = j == std::string::npos ? dir_path.size() : j;
        const std::string part = dir_path.substr(i, end - i);
        if (part == "." || part == "..") {
            message = "path must not contain '.' or '..': '" + dir_path + "'";
            return EndpointError::invalid_path;
        }
        if (!part.empty())
            parts.push_back(part);
        if (j == std::string::npos)
            break;
        i = j + 1;
    }

    Fd cur(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!cur.valid()) {
        message = errno_text("cannot open", "/");
        return EndpointError::system;
    }
    struct stat st{};
    if (::fstat(cur.get(), &st) != 0) {
        message = errno_text("cannot stat", "/");
        return EndpointError::system;
    }
    std::string walked;

    for (std::size_t k = 0; k <= parts.size(); ++k) {
        const bool is_final = k == parts.size();
        const std::string shown = walked.empty() ? std::string("/") : walked;

        if (is_final) {
            if (!S_ISDIR(st.st_mode)) {
                message = "'" + shown + "' is not a directory";
                return EndpointError::insecure_path;
            }
            if (st.st_uid != id.euid) {
                message = "'" + shown + "' is not owned by the current user";
                return EndpointError::insecure_path;
            }
            if ((st.st_mode & 0077) != 0) {
                char buf[64];
                std::snprintf(buf, sizeof buf, "%04o", st.st_mode & 07777U);
                message = "'" + shown + "' is accessible by other users (mode " + buf
                    + "; 0700 required)";
                return EndpointError::insecure_path;
            }
            out = std::move(cur);
            return EndpointError::none;
        }

        // `cur` is an ancestor.
        if (st.st_uid != 0 && st.st_uid != id.euid) {
            message = "ancestor '" + shown + "' is owned by another user";
            return EndpointError::insecure_path;
        }
        const bool shared = group_or_other_writable(st.st_mode);
        const bool sticky = (st.st_mode & S_ISVTX) != 0;
        if (shared && !sticky) {
            message = "ancestor '" + shown + "' is writable by other users";
            return EndpointError::insecure_path;
        }

        const std::string& part = parts[k];
        const std::string next = walked + "/" + part;
        Fd child(::openat(cur.get(), part.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!child.valid() && errno == ENOENT && create_leaf && k + 1 == parts.size()) {
            if (::mkdirat(cur.get(), part.c_str(), 0700) != 0 && errno != EEXIST) {
                message = errno_text("cannot create", next);
                return EndpointError::system;
            }
            child.reset(::openat(cur.get(), part.c_str(),
                                 O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        }
        if (!child.valid()) {
            if (errno == ENOENT) {
                message = "'" + next + "' does not exist";
                return EndpointError::missing;
            }
            if (errno == ELOOP || errno == ENOTDIR) {
                message = "'" + next + "' is a symbolic link or not a directory";
                return EndpointError::insecure_path;
            }
            message = errno_text("cannot open", next);
            return EndpointError::system;
        }
        struct stat cst{};
        if (::fstat(child.get(), &cst) != 0) {
            message = errno_text("cannot stat", next);
            return EndpointError::system;
        }
        if (shared && cst.st_uid != id.euid) {
            // Inside a sticky shared directory only an entry we own is safe:
            // nobody else can rename or replace it.
            message = "'" + next + "' is inside the shared directory '" + shown
                + "' but is not owned by the current user";
            return EndpointError::insecure_path;
        }
        cur = std::move(child);
        st = cst;
        walked = next;
    }
    return EndpointError::system;   // unreachable
}

bool split_socket_path(const std::string& path, std::string& dir, std::string& name)
{
    if (path.empty() || path.front() != '/')
        return false;
    const std::size_t slash = path.rfind('/');
    name = path.substr(slash + 1);
    dir = slash == 0 ? std::string("/") : path.substr(0, slash);
    if (name.empty() || name == "." || name == ".." || name.size() > 64)
        return false;
    return true;
}

std::string default_socket_path()
{
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime == nullptr || runtime[0] != '/')
        return {};
    std::string base(runtime);
    while (base.size() > 1 && base.back() == '/')
        base.pop_back();
    return base + "/ciayn-audio/control.sock";
}

EndpointError ControlEndpoint::open(const std::string& socket_path, bool create_dir,
                                    const Identity& id, std::string& message)
{
    close();
    std::string dir_path;
    std::string name;
    if (!split_socket_path(socket_path, dir_path, name)) {
        message = "invalid socket path '" + socket_path
            + "' (absolute path; name of 1-64 bytes, not '.' or '..')";
        return EndpointError::invalid_path;
    }

    Fd dir;
    if (const auto e = open_secure_dir(dir_path, create_dir, id, dir, message);
        e != EndpointError::none)
        return e;

    const std::string lock_name = name + ".lock";

    // 1. Lock file: create exclusively, or open the existing one; verify it.
    Fd lock(::openat(dir.get(), lock_name.c_str(),
                     O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (lock.valid()) {
        if (::fchmod(lock.get(), 0600) != 0) {
            message = errno_text("cannot chmod", lock_name);
            return EndpointError::system;
        }
    } else if (errno == EEXIST) {
        lock.reset(::openat(dir.get(), lock_name.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC));
        if (!lock.valid()) {
            message = errno == ELOOP ? "lock file '" + lock_name + "' is a symbolic link"
                                     : errno_text("cannot open lock file", lock_name);
            return errno == ELOOP ? EndpointError::insecure_path : EndpointError::system;
        }
    } else {
        message = errno_text("cannot create lock file", lock_name);
        return EndpointError::system;
    }
    struct stat lst{};
    if (::fstat(lock.get(), &lst) != 0) {
        message = errno_text("cannot stat", lock_name);
        return EndpointError::system;
    }
    if (!S_ISREG(lst.st_mode) || lst.st_uid != id.euid || (lst.st_mode & 07777) != 0600
        || lst.st_nlink != 1) {
        message = "lock file '" + lock_name
            + "' is not a private regular file (owner, mode 0600, single link required)";
        return EndpointError::insecure_path;
    }

    // 2. Exclusive lock.
    if (::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK) {
            message = "control socket in use by another process: '" + socket_path + "'";
            return EndpointError::in_use;
        }
        message = errno_text("cannot lock", lock_name);
        return EndpointError::system;
    }

    // 3. The name must still refer to the inode we locked.
    struct stat again{};
    if (::fstatat(dir.get(), lock_name.c_str(), &again, AT_SYMLINK_NOFOLLOW) != 0
        || again.st_dev != lst.st_dev || again.st_ino != lst.st_ino) {
        message = "lock file '" + lock_name + "' was replaced during startup";
        return EndpointError::insecure_path;
    }

    // 4. Stale socket (we hold the lock, so its owner is dead).
    struct stat sst{};
    if (::fstatat(dir.get(), name.c_str(), &sst, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISSOCK(sst.st_mode) || sst.st_uid != id.euid) {
            message = "'" + socket_path + "' exists and is not a stale control socket; "
                "it was left untouched";
            return EndpointError::foreign_file;
        }
        if (::unlinkat(dir.get(), name.c_str(), 0) != 0) {
            message = errno_text("cannot remove stale socket", socket_path);
            return EndpointError::system;
        }
    } else if (errno != ENOENT) {
        message = errno_text("cannot stat", socket_path);
        return EndpointError::system;
    }

    // 5. Bind through the validated directory fd, then listen.
    Fd sock(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!sock.valid()) {
        message = errno_text("cannot create socket", socket_path);
        return EndpointError::system;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const int len = std::snprintf(addr.sun_path, sizeof addr.sun_path, "/proc/self/fd/%d/%s",
                                  dir.get(), name.c_str());
    if (len <= 0 || static_cast<std::size_t>(len) >= sizeof addr.sun_path) {
        message = "socket name too long";
        return EndpointError::invalid_path;
    }
    const mode_t old_mask = ::umask(0177);
    const int rc = ::bind(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof addr);
    const int bind_errno = errno;
    ::umask(old_mask);
    if (rc != 0) {
        errno = bind_errno;
        message = errno_text("cannot bind", socket_path);
        return EndpointError::system;
    }
    struct stat bst{};
    if (::fchmodat(dir.get(), name.c_str(), 0600, 0) != 0
        || ::fstatat(dir.get(), name.c_str(), &bst, AT_SYMLINK_NOFOLLOW) != 0
        || !S_ISSOCK(bst.st_mode) || bst.st_uid != id.euid || (bst.st_mode & 07777) != 0600) {
        ::unlinkat(dir.get(), name.c_str(), 0);
        message = "bound socket '" + socket_path + "' failed verification";
        return EndpointError::system;
    }
    if (::listen(sock.get(), 16) != 0) {
        ::unlinkat(dir.get(), name.c_str(), 0);
        message = errno_text("cannot listen", socket_path);
        return EndpointError::system;
    }

    dir_ = std::move(dir);
    lock_ = std::move(lock);
    listen_ = std::move(sock);
    name_ = name;
    lock_name_ = lock_name;
    path_ = socket_path;
    lock_inode_ = static_cast<std::uint64_t>(lst.st_ino);
    return EndpointError::none;
}

void ControlEndpoint::close() noexcept
{
    if (listen_.valid()) {
        listen_.reset();
        if (dir_.valid() && !name_.empty())
            ::unlinkat(dir_.get(), name_.c_str(), 0);   // while still holding the lock
    }
    lock_.reset();   // releases the flock; the lock file stays
    dir_.reset();
    name_.clear();
    path_.clear();
}

} // namespace ciayn::control
