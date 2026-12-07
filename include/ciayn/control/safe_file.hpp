// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Crash-safe file primitives relative to a validated directory fd (M17,
// user presets). Never used by the real-time path.
//
//   write_atomic   temp file (O_EXCL|O_NOFOLLOW, 0600) -> write -> fsync ->
//                  renameat2(RENAME_NOREPLACE) for create / renameat for
//                  replace -> fsync(dir). A crash at any step leaves either
//                  the old complete file or the new complete file; at worst
//                  an ignored ".<name>.tmp-*" remains.
//   read_regular   openat(O_NOFOLLOW), then fstat: a regular file, owned by
//                  the effective user, nlink == 1, size <= max_bytes.
//   DirLock        flock() on a lock file that is never unlinked.

#include <ciayn/control/secure_dir.hpp>

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>

namespace ciayn::control {

enum class WriteMode { create_new, replace };

// Test-only fault injection: the write stops after step `step`
// (1 temp written, 2 temp synced, 3 renamed). With `crash`, the function
// returns immediately as if the process had died (no cleanup); otherwise
// it fails like a system error and removes its temp file.
struct WriteFault {
    int step{0};          // 0 = none
    bool crash{false};
};

// Returns true on success. On failure `error` names the step and errno
// text; `exists` is set when create_new found the name taken.
[[nodiscard]]
bool write_atomic(int dirfd, const std::string& name, std::string_view data, WriteMode mode,
                  std::string& error, bool* exists = nullptr, const WriteFault* fault = nullptr);

enum class ReadResult { ok, missing, not_regular, foreign_owner, linked, too_large, io_error };

[[nodiscard]] const char* to_string(ReadResult r) noexcept;

[[nodiscard]]
ReadResult read_regular(int dirfd, const std::string& name, std::size_t max_bytes, const Identity& id,
                        std::string& out, std::string& error);

// Removes ".<x>.tmp-*" files older than `max_age` (best effort).
void remove_stale_temps(int dirfd, std::chrono::seconds max_age);

// Lowercase hex of `bytes` random bytes (std::random_device).
[[nodiscard]] std::string random_hex(std::size_t bytes);

// Advisory lock on "<dir>/<name>" (created 0600 if missing, never removed).
class DirLock {
public:
    enum class Kind { shared, exclusive };
    // Why lock() failed: `timeout` = held by someone else (busy);
    // `no_lock_file` = the lock file does not exist and cannot be created
    // (read-only directory), so no other process can hold it either.
    enum class Failure { none, timeout, no_lock_file, error };
    DirLock() = default;
    // Blocks at most `timeout` (polling every 5 ms). False on timeout or
    // error. A shared lock falls back to a read-only open of an existing
    // lock file (read-only directory or file system).
    [[nodiscard]] bool lock(int dirfd, const char* name, Kind kind, std::chrono::milliseconds timeout,
                            std::string& error, Failure* failure = nullptr);
    void unlock() noexcept { fd_.reset(); }
    [[nodiscard]] bool held() const noexcept { return fd_.valid(); }

private:
    Fd fd_;
};

} // namespace ciayn::control
