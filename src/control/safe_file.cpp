// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/safe_file.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace ciayn::control {

namespace {

std::string err(const char* step, const std::string& name)
{
    return std::string(step) + " '" + name + "': " + std::strerror(errno);
}

// Write all of `data` (EINTR-safe).
bool write_all(int fd, std::string_view data)
{
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

// Rename without replacing: renameat2(RENAME_NOREPLACE), or on file systems
// without it, linkat + unlinkat (EEXIST if taken).
int rename_noreplace(int dirfd, const char* from, const char* to)
{
    if (::renameat2(dirfd, from, dirfd, to, RENAME_NOREPLACE) == 0)
        return 0;
    if (errno != EINVAL && errno != ENOSYS)
        return -1;
    if (::linkat(dirfd, from, dirfd, to, 0) != 0)
        return -1;
    ::unlinkat(dirfd, from, 0);
    return 0;
}

} // namespace

bool write_atomic(int dirfd, const std::string& name, std::string_view data, WriteMode mode,
                  std::string& error, bool* exists, const WriteFault* fault)
{
    if (exists != nullptr)
        *exists = false;
    const std::string tmp = "." + name + ".tmp-" + random_hex(8);
    Fd fd(::openat(dirfd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd.valid()) {
        error = err("create temporary file for", name);
        return false;
    }
    const auto fail = [&](const char* step) {
        error = err(step, name);
        fd.reset();
        ::unlinkat(dirfd, tmp.c_str(), 0);
        return false;
    };
    const auto injected = [&](int step) -> int {   // 0 continue, 1 crash, 2 fail
        if (fault == nullptr || fault->step != step)
            return 0;
        return fault->crash ? 1 : 2;
    };

    if (!write_all(fd.get(), data))
        return fail("write");
    if (int f = injected(1)) {
        if (f == 1)
            return false;
        errno = EIO;
        return fail("write (injected)");
    }
    if (::fsync(fd.get()) != 0)
        return fail("fsync");
    if (int f = injected(2)) {
        if (f == 1)
            return false;
        errno = EIO;
        return fail("fsync (injected)");
    }
    fd.reset();

    if (mode == WriteMode::create_new) {
        if (rename_noreplace(dirfd, tmp.c_str(), name.c_str()) != 0) {
            const int e = errno;
            if (e == EEXIST && exists != nullptr)
                *exists = true;
            ::unlinkat(dirfd, tmp.c_str(), 0);
            errno = e;
            error = err(e == EEXIST ? "refusing to overwrite" : "rename", name);
            return false;
        }
    } else if (::renameat(dirfd, tmp.c_str(), dirfd, name.c_str()) != 0) {
        const int e = errno;
        ::unlinkat(dirfd, tmp.c_str(), 0);
        errno = e;
        error = err("rename", name);
        return false;
    }
    if (int f = injected(3)) {
        if (f == 1)
            return false;
        errno = EIO;
        error = err("directory fsync (injected)", name);
        return false;   // the new file is in place (as after a real dir-fsync failure)
    }
    if (::fsync(dirfd) != 0) {
        error = err("directory fsync", name);
        return false;
    }
    return true;
}

const char* to_string(ReadResult r) noexcept
{
    switch (r) {
    case ReadResult::ok:            return "ok";
    case ReadResult::missing:       return "missing";
    case ReadResult::not_regular:   return "not a regular file";
    case ReadResult::foreign_owner: return "owned by another user";
    case ReadResult::linked:        return "has more than one hard link";
    case ReadResult::too_large:     return "too large";
    case ReadResult::io_error:      return "read error";
    }
    return "unknown";
}

ReadResult read_regular(int dirfd, const std::string& name, std::size_t max_bytes, const Identity& id,
                        std::string& out, std::string& error)
{
    out.clear();
    // O_NONBLOCK: a FIFO planted under the name must not block the open.
    Fd fd(::openat(dirfd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY));
    if (!fd.valid()) {
        if (errno == ENOENT) {
            error = name + ": missing";
            return ReadResult::missing;
        }
        if (errno == ELOOP) {
            error = name + ": is a symbolic link";
            return ReadResult::not_regular;
        }
        error = err("open", name);
        return ReadResult::io_error;
    }
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) {
        error = err("stat", name);
        return ReadResult::io_error;
    }
    if (!S_ISREG(st.st_mode)) {
        error = name + ": not a regular file";
        return ReadResult::not_regular;
    }
    if (st.st_uid != id.euid) {
        error = name + ": owned by another user";
        return ReadResult::foreign_owner;
    }
    if (st.st_nlink != 1) {
        error = name + ": has more than one hard link";
        return ReadResult::linked;
    }
    if (st.st_size < 0 || static_cast<std::size_t>(st.st_size) > max_bytes) {
        error = name + ": larger than " + std::to_string(max_bytes) + " bytes";
        return ReadResult::too_large;
    }
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::read(fd.get(), out.data() + done, out.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done += static_cast<std::size_t>(n);
    }
    // One extra byte: the file grew after fstat (it is replaced, never
    // appended to, so this means something odd is going on).
    char extra = 0;
    if (done != out.size() || ::read(fd.get(), &extra, 1) > 0) {
        error = name + ": changed while reading";
        return ReadResult::io_error;
    }
    return ReadResult::ok;
}

void remove_stale_temps(int dirfd, std::chrono::seconds max_age)
{
    const int dup = ::fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
    if (dup < 0)
        return;
    DIR* d = ::fdopendir(dup);
    if (d == nullptr) {
        ::close(dup);
        return;
    }
    ::rewinddir(d);
    const std::time_t now = std::time(nullptr);
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n.size() < 2 || n[0] != '.' || n.find(".tmp-") == std::string::npos)
            continue;
        struct stat st {};
        if (::fstatat(dirfd, n.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
            continue;
        if (now - st.st_mtime >= max_age.count())
            ::unlinkat(dirfd, n.c_str(), 0);
    }
    ::closedir(d);
}

std::string random_hex(std::size_t bytes)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::random_device rd;
    std::string s;
    s.reserve(bytes * 2);
    for (std::size_t i = 0; i < bytes; i += 4) {
        std::uint32_t w = rd();
        for (std::size_t k = 0; k < 8 && s.size() < bytes * 2; ++k) {
            s += hex[w & 0xFU];
            w >>= 4U;
        }
    }
    return s;
}

bool DirLock::lock(int dirfd, const char* name, Kind kind, std::chrono::milliseconds timeout,
                   std::string& error, Failure* failure)
{
    if (failure != nullptr)
        *failure = Failure::error;
    fd_.reset(::openat(dirfd, name, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd_.valid() && kind == Kind::shared && (errno == EACCES || errno == EROFS || errno == EPERM)) {
        // Read-only directory or file system: an existing lock file can
        // still be locked through a read-only descriptor.
        error = err("open lock", name);
        fd_.reset(::openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        if (!fd_.valid()) {
            if (errno == ENOENT && failure != nullptr)
                *failure = Failure::no_lock_file;
            return false;
        }
    }
    if (!fd_.valid()) {
        error = err("open lock", name);
        return false;
    }
    struct stat st {};
    if (::fstat(fd_.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
        error = std::string(name) + ": lock is not a regular file";
        fd_.reset();
        return false;
    }
    const int op = (kind == Kind::exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (::flock(fd_.get(), op) == 0) {
            if (failure != nullptr)
                *failure = Failure::none;
            error.clear();
            return true;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            error = err("flock", name);
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            error = std::string("timed out waiting for ") + name;
            if (failure != nullptr)
                *failure = Failure::timeout;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    fd_.reset();
    return false;
}

} // namespace ciayn::control
