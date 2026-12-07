// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Preset import / export (M18 §1–2). Qt-free.
//
// An export is a schema-v1 preset document with one extra top-level member:
//   "export": {"format": "ciayn-preset-export", "format_version": 1,
//              "exported_at": "...", "exported_by": {"app": ..., "version": ...},
//              "origin": "custom" | "factory", ["factory": "demo"]}
// so it is also a valid M17 preset file. A raw <id>.json from another
// installation is accepted as well. Every import is validated exactly like a
// locally created preset (parse_preset) and never overwrites anything.

#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/preset_file.hpp>
#include <ciayn/presets/preset_store.hpp>
#include <ciayn/presets/progress.hpp>

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ciayn::presets {

inline constexpr std::size_t max_import_bytes = 128 * 1024;
inline constexpr const char* export_format_name = "ciayn-preset-export";

// Reads a user-chosen file: O_NOFOLLOW on the final component, a regular
// file only (no FIFO, device, directory), at most `max_bytes`, read to EOF
// and checked against its size. code: not_found | invalid_value | io_error.
OpResult read_input(const std::string& path, std::size_t max_bytes, std::string& out);

// Writes a user-chosen file atomically (0600). Without `overwrite` an
// existing name (file or symlink) is refused with "exists"; with it the
// directory entry is replaced (a symlink is replaced, never followed). A
// failure leaves no file or the old one.
OpResult write_output(const std::string& path, std::string_view data, bool overwrite,
                      const control::WriteFault* fault = nullptr);

// Export of a custom preset (its stored bytes plus "export"; the file is
// untouched) or a factory preset ("Neutral (factory)" / "Demo (factory)",
// a fresh id, origin factory). `ref`: a preset id, "neutral" or "demo".
OpResult make_export(const PresetStore& store, const std::string& ref, std::string& text,
                     std::string* name = nullptr);

enum class ImportStatus { ready, needs_migration, already_present, conflict, incompatible, corrupted };
[[nodiscard]] const char* to_string(ImportStatus s) noexcept;

enum class NamePolicy { rename, skip };

struct ImportOptions {
    NamePolicy on_conflict{NamePolicy::rename};
    std::string name;   // explicit final name (overrides the policy)
    std::span<const AddedParameter> added{added_parameters()};   // test hook: schema migration table
};

struct ImportPlan {
    ImportStatus status{ImportStatus::corrupted};
    std::string error;                 // corrupted / incompatible / refused name / library error
    std::string code;                  // library error code (busy, io_error) when no plan could be made
    Preset candidate;                  // the parsed document (when parseable)
    std::string origin;                // "custom" | "factory" | "" (a plain preset file)
    std::string exported_by;           // version, if an export
    std::string exported_at;
    std::vector<std::string> warnings; // rate warnings, newer exporter
    std::vector<std::string> summary;  // "id: value" for every non-neutral parameter
    bool id_conflict{false};           // same id, different content: a new id is used
    bool name_conflict{false};         // the name is taken (by another preset)
    bool migration{false};             // older schema: upgraded on import
    std::string action;                // "create" | "none" (already present) | "skip" | "refuse"
    std::string final_id;
    std::string final_name;
    std::string fingerprint;           // of the library the plan was made against
    [[nodiscard]] bool importable() const noexcept { return action == "create"; }
};

// Read-only preview against the library (shared lock).
ImportPlan plan_import(const PresetStore& store, std::string_view text, const ImportOptions& options);

// SHA-256 identifying a library state (sorted ids and file digests, unsafe
// files by their verdict, and the startup file).
[[nodiscard]] std::string fingerprint_of(const LibraryScan& scan);

// "1.2.10" vs "1.10": -1, 0, 1 (numeric fields, missing = 0).
[[nodiscard]] int compare_versions(std::string_view a, std::string_view b) noexcept;

namespace detail {
// The plan itself, against an already read library (used under either lock).
ImportPlan plan_against(const LibraryScan& scan, std::string_view text, const ImportOptions& options);
// The document that is stored for an importable plan (≤ max_file_bytes).
OpResult imported_document(const ImportPlan& plan, std::string& text);
} // namespace detail

} // namespace ciayn::presets
