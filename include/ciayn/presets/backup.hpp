// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Whole-library backup and restore planning (M18 §3–4.1). Qt-free.
//
// A backup is one JSON file ("*.ciayn-backup"): every safe, validly named
// preset file byte-exact (base64) with its SHA-256 and status (ok,
// upgraded, invalid, incompatible), the startup selection, the unsafe files
// that were left out ("excluded") and a manifest digest over all of it.
// Checksums detect corruption and tampering by accident, not by intent:
// they are integrity checks, not authenticity.

#include <ciayn/presets/preset_store.hpp>
#include <ciayn/presets/transfer.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ciayn::presets {

inline constexpr const char* backup_format_name = "ciayn-preset-backup";
inline constexpr int backup_format_version = 1;
inline constexpr std::size_t max_backup_entries = 1000;
inline constexpr std::size_t max_backup_bytes = 96u * 1024u * 1024u;

struct BackupEntry {
    std::string id;
    Status status{Status::invalid};
    std::string name;            // when known (ok / upgraded)
    int schema{0};               // 0 = unknown
    std::uint64_t revision{0};   // 0 = unknown
    std::string sha256;
    std::string content;         // the exact file bytes
};

struct BackupExcluded {
    std::string id;
    std::string reason;
};

struct Backup {
    std::string created_at;
    std::string created_by;        // version
    std::string startup{"neutral"};
    bool startup_explicit{false};
    std::vector<BackupEntry> entries;     // sorted by id
    std::vector<BackupExcluded> excluded; // sorted by id
};

// Builds a backup of an already read library (no lock taken here).
[[nodiscard]] Backup backup_of(const LibraryScan& scan, const Progress& progress = {});
[[nodiscard]] std::string serialize_backup(const Backup& b);
[[nodiscard]] std::string manifest_digest(const Backup& b);

// Reads the library under the shared lock and serialises it.
OpResult make_backup(const PresetStore& store, std::string& text, Backup* info = nullptr,
                     const Progress& progress = {});

struct VerifyResult {
    bool ok{false};
    bool cancelled{false};
    std::string error;                  // the first problem: the whole archive is refused
    std::vector<std::string> warnings;  // e.g. startup reference not restorable
    Backup backup;                      // when ok
};

// Read-only, complete verification. Any problem refuses the whole archive.
[[nodiscard]] VerifyResult verify_backup(std::string_view text, const Progress& progress = {});

// ---------------------------------------------------------------- restore plan

enum class RestoreMode { merge, replace };
enum class ConflictPolicy { keep_local, keep_both, use_backup };
enum class StartupPolicy { keep, backup };

struct RestoreOptions {
    RestoreMode mode{RestoreMode::merge};
    ConflictPolicy on_conflict{ConflictPolicy::keep_local};
    StartupPolicy startup{StartupPolicy::keep};   // replace mode always uses the backup's
};

struct RestoreItem {
    std::string id;          // in the backup (or local, for remove)
    std::string name;        // known name, else ""
    std::string status;      // ok | upgraded | invalid | incompatible (backup entry); local status for remove
    // add | add_readonly | already_present | replace | keep_both | remove | omitted
    std::string action;
    std::string reason;      // omitted: excluded_at_backup | conflict_kept_local | skipped_by_policy |
                             //          conflict_unrewritable; also notes for other actions
    std::string final_id;    // where it ends up (keep_both: a new id)
    std::string final_name;  // keep_both / renamed: the new name
    std::string bytes;       // the content written (not for remove / omitted / already_present)
};

struct RestorePlan {
    RestoreOptions options;
    std::vector<RestoreItem> items;
    std::vector<std::string> not_managed;   // local unsafe files: never read, changed or removed
    std::string startup_before;
    std::string startup_after;
    std::vector<std::string> warnings;      // startup substitutions, remappings
    bool needs_snapshot{false};             // something is replaced or removed
    bool exact{false};                      // the library will equal the backup exactly
    std::string fingerprint;                // of the library planned against
    [[nodiscard]] std::size_t count(std::string_view action) const;
    [[nodiscard]] std::vector<const RestoreItem*> omitted() const;
};

// Read-only plan against the library (shared lock).
OpResult plan_restore(const PresetStore& store, const Backup& backup, const RestoreOptions& options,
                      RestorePlan& out);

namespace detail {
[[nodiscard]] RestorePlan restore_against(const LibraryScan& scan, const Backup& backup,
                                          const RestoreOptions& options);
}

} // namespace ciayn::presets
