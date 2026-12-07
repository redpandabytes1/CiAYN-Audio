// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// User preset storage (M17): one <id>.json per preset plus startup.json in
// a private directory ($XDG_CONFIG_HOME/CiAYN/presets, 0700).
//
// Safety:
//   * the directory is validated with open_secure_dir (owner, mode, no
//     symlinks); every access is relative to its fd, with O_NOFOLLOW;
//   * files are replaced with write_atomic (never partially written);
//   * mutations hold an exclusive flock on ".lock" (never unlinked) and
//     re-read what they change under it: create never overwrites, update /
//     rename / remove need the caller's revision (else "conflict");
//   * every reader (list, read, startup, resolve) holds a shared lock
//     while it reads (M18): a reader never observes a multi-file change in
//     progress. If the lock cannot be had in time the result is "busy" and
//     nothing is read.
//
// Deleting the startup preset first moves startup.json to a replacement,
// then unlinks the preset; a failed unlink restores the old selection. So
// startup.json never names a missing preset, even after a crash.

#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/preset_file.hpp>
#include <ciayn/presets/progress.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace ciayn::presets {

struct OpResult {
    bool ok{true};
    std::string code;      // not_found | invalid_value | conflict | exists | factory_immutable |
                           // incompatible | io_error | insecure_path | busy
    std::string message;
};

struct Entry {
    std::string id;
    Status status{Status::invalid};
    std::string error;     // invalid / incompatible
    Preset preset;         // when ok / upgraded
};

struct RemoveResult : OpResult {
    bool deleted{false};
    bool startup_changed{false};
    std::string startup;   // the startup selection afterwards (text)
};

// The raw bytes of the library (M18): every preset-named file and
// startup.json, as read under one lock. `result` is read_regular's verdict:
// anything but ok is an unsafe file (symlink, hard link, foreign owner,
// oversize, not regular) that is never read.
struct RawFile {
    std::string id;
    control::ReadResult result{control::ReadResult::ok};
    std::string bytes;   // when ok
    std::string error;   // otherwise
};
struct LibraryScan {
    std::vector<RawFile> files;            // sorted by id
    control::ReadResult startup_result{control::ReadResult::missing};
    std::string startup_bytes;             // when ok
};

struct ImportOptions;   // transfer.hpp
struct ImportPlan;
struct Backup;          // backup.hpp
struct RestoreOptions;
struct RestorePlan;

// Outcome of PresetStore::restore (M18 §4).
struct RestoreResult : OpResult {
    bool cancelled{false};
    bool exact{false};                  // the library now equals the backup exactly
    std::string snapshot;               // safety backup written before the change ("" if none)
    std::string startup_before;
    std::string startup_after;
    std::size_t written{0};             // files created or replaced
    std::size_t removed{0};
    bool recovered_earlier{false};      // an interrupted restore was rolled back / finished first
};

// What the engine starts with.
struct Resolved {
    std::string requested;   // "startup", "neutral", "custom:<id>", ...
    std::string loaded;      // "neutral" | "demo" | "custom:<id>"
    bool custom{false};
    Preset preset;           // when custom
    control::ChainConfig config;
    std::string error;       // non-empty: fell back to neutral
    bool busy{false};        // the library was locked by a writer: nothing was read
};

class PresetStore {
public:
    // $XDG_CONFIG_HOME/CiAYN/presets, else $HOME/.config/CiAYN/presets
    // (empty if neither is set / absolute).
    [[nodiscard]] static std::string default_dir();

    // Opens (and with `create`, creates 0700, including a missing parent
    // "CiAYN" directory) and validates the directory.
    OpResult open(const std::string& dir, bool create,
                  const control::Identity& id = control::Identity::current());
    [[nodiscard]] bool is_open() const noexcept { return dir_.valid(); }
    [[nodiscard]] int dir_fd() const noexcept { return dir_.get(); }
    [[nodiscard]] const std::string& dir() const noexcept { return path_; }

    // Custom presets (ok, upgraded, invalid, incompatible), sorted by name.
    // Reads under the shared lock; `busy` if a writer holds the library
    // longer than the reader wait.
    OpResult list(std::vector<Entry>& out) const;
    // Convenience: empty on any error.
    [[nodiscard]] std::vector<Entry> list() const;

    OpResult read(const std::string& id, Preset& out) const;
    OpResult create(const std::string& name, const std::string& description,
                    const control::ChainConfig& config, const Source& source,
                    std::uint32_t sample_rate, Preset& out);
    OpResult update(const std::string& id, std::uint64_t expected_revision,
                    const control::ChainConfig& config, Preset& out);
    OpResult rename(const std::string& id, std::uint64_t expected_revision, const std::string& name,
                    const std::string* description, Preset& out);
    // `from` is a custom id or a factory name.
    OpResult duplicate(const std::string& from, const std::string& name, Preset& out);
    // expected_revision 0 = any. `startup_replacement` ("neutral", "demo",
    // "custom:<id>") is required when the preset is the startup selection.
    RemoveResult remove(const std::string& id, std::uint64_t expected_revision,
                        const std::string& startup_replacement);

    // The startup selection; missing startup.json = neutral (`explicit_`
    // false). An unreadable / invalid file is an error.
    OpResult startup(Selection& out, bool* is_explicit = nullptr) const;
    OpResult set_startup(const std::string& selection);

    // Engine start-up: resolves "startup" / "neutral" / "demo" /
    // "custom:<id>" under a shared lock, waiting at most `wait`. If the
    // lock is not obtained, nothing is read: neutral with busy = true (the
    // caller may retry). Otherwise never fails: on any problem returns
    // neutral with `error`.
    [[nodiscard]] Resolved resolve(const std::string& requested,
                                   std::chrono::milliseconds wait = std::chrono::milliseconds(500)) const;

    // How long list / read / startup wait for the shared lock (default 2 s).
    void set_reader_wait(std::chrono::milliseconds wait) noexcept { reader_wait_ = wait; }
    // Test hook: number of preset / startup files opened for reading.
    [[nodiscard]] std::uint64_t file_reads() const noexcept { return file_reads_; }

    // ---- test hooks ---------------------------------------------------
    // --- M18 transfer / backup (transfer.cpp, backup.cpp) ---
    // Every preset-named file's bytes and startup.json, under the shared lock.
    OpResult scan(LibraryScan& out) const;
    // SHA-256 identifying the library's exact state (files and startup).
    OpResult fingerprint(std::string& out) const;
    // The stored bytes of one preset (shared lock); not validated.
    OpResult read_raw(const std::string& id, std::string& bytes) const;
    // Imports a preset document (export or raw preset file) under the
    // exclusive lock: re-plans against the current library and refuses with
    // "conflict" if its fingerprint differs from `expected_fingerprint`
    // (when non-empty). Never overwrites a preset.
    OpResult import_preset(std::string_view text, const ImportOptions& options,
                           const std::string& expected_fingerprint, ImportPlan& plan, Preset& out);

    // Restores a verified backup transactionally (M18 §4.2): snapshot and
    // staging under the shared lock, then journal, originals, apply and
    // commit under the exclusive lock. An error rolls everything back; a
    // crash is recovered by the next writer (recover_pending). Refused with
    // "conflict" if the library no longer matches `expected_fingerprint`
    // (when non-empty). `progress` may cancel until the exclusive phase.
    RestoreResult restore(const Backup& backup, const RestoreOptions& options,
                          const std::string& expected_fingerprint, const Progress& progress,
                          RestorePlan* plan_out = nullptr);
    // Rolls back (or finishes, if committed) an interrupted restore.
    // `what`: "" (nothing pending), "rolled_back" or "completed".
    OpResult recover_pending(std::string* what = nullptr);
    // True if an interrupted restore's journal is present.
    [[nodiscard]] bool restore_pending() const;

    // Test-only: stop a restore at a phase ('A'..'J'; `index` = the file
    // within a per-file phase, -1 = any), as an error (rolled back in
    // process) or a crash (left for recovery). `recovery_crash_after`: a
    // recovery "dies" after that many steps (0 = never).
    struct RestoreFault {
        char phase{0};
        int index{-1};
        bool crash{false};
    };
    struct Faults {
        control::WriteFault preset_write;    // create / update / rename / duplicate
        control::WriteFault startup_write;   // set_startup and the remove() step
        control::WriteFault startup_restore; // remove(): restoring after a failed unlink
        bool fail_unlink{false};             // remove(): unlink fails (EIO)
        bool crash_before_unlink{false};     // remove(): "dies" after the startup write
        RestoreFault restore_at;             // M18 restore transaction
        int recovery_crash_after{0};
        int fsync_delay_ms{0};               // added per staged file (slow-disk simulation)
        int snapshot_name_taken{0};          // restore(): the first N safety-snapshot names
                                             // tried are "pre-restore-taken.ciayn-backup"
    };
    Faults faults;

private:
    // Readers without locking: for callers that already hold a lock.
    OpResult list_u(std::vector<Entry>& out) const;
    OpResult read_u(const std::string& id, Preset& out) const;
    OpResult startup_u(Selection& out, bool* is_explicit) const;
    OpResult scan_u(LibraryScan& out, bool with_bytes = true) const;
    // Finishes or rolls back an interrupted restore (exclusive lock held).
    OpResult recover_u(std::string* what = nullptr);
    // Logical pre-restore view for readers when an interrupted journal is
    // present (resolve only): reads `id` as it was before the restore.
    OpResult read_logical_u(const std::string& id, Preset& out) const;
    OpResult startup_logical_u(Selection& out) const;
    // Shared lock for a reader: ok (lock held, or no lock file can exist),
    // or busy / io_error.
    OpResult lock_shared(control::DirLock& lock, std::chrono::milliseconds wait) const;

    OpResult check_name_free(const std::string& name, const std::string& except_id) const;
    OpResult write_preset(const Preset& p, bool create);
    OpResult lock_exclusive(control::DirLock& lock) const;

    control::Fd dir_;
    std::string path_;
    control::Identity identity_{control::Identity::current()};
    std::chrono::milliseconds reader_wait_{2000};
    mutable std::uint64_t file_reads_{0};
};

} // namespace ciayn::presets
