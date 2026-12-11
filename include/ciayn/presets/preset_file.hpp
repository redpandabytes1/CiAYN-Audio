// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// User preset file format, schema v3 (M17; v2 adds the effect switches in 1.1, v3 widens two ranges in 1.2). Pure functions: no file I/O.
//
// {
//   "format": "ciayn-preset", "schema_version": 1,
//   "id": "<32 lowercase hex>", "name": "...", "description": "...",
//   "created": "YYYY-MM-DDTHH:MM:SSZ", "modified": "...", "revision": N,
//   "source": {"kind": "factory", "preset": "demo"}
//           | {"kind": "custom", "id": "...", "name": "..."} | null,
//   "created_with": {"app": "ciayn-audio", "version": "...", "sample_rate": 48000},
//   "parameters": { <every registry parameter, get_parameters format> }
// }
//
// Unknown top-level members are preserved on rewrite. An unknown parameter
// makes the file incompatible (never silently dropped). Parameters added by
// a later schema are filled from added_parameters() when reading an older
// file ("upgraded"); files are only ever written in the current schema.

#include <ciayn/control/json.hpp>
#include <ciayn/control/parameters.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ciayn::presets {

// Schema 2 (v1.1): adds the effect switches (and, from Batch 2, the
// limiter output and surround extensions); see added_parameters().
// Schema 3 (v1.2): no new parameters; reverb.dry may be up to 2.0 and
// surround.width up to 5.0. Written so that CiAYN 1.1 lists such a file as
// "incompatible" (never loaded or changed) instead of "invalid". Schema-2
// files read as "ok" with every value unchanged.
inline constexpr int schema_version = 3;
inline constexpr std::size_t max_file_bytes = 64 * 1024;
inline constexpr std::size_t max_name_chars = 64;
inline constexpr std::size_t max_description_bytes = 512;
inline constexpr const char* format_name = "ciayn-preset";
inline constexpr const char* startup_format_name = "ciayn-startup";

enum class Status { ok, upgraded, invalid, incompatible };
[[nodiscard]] const char* to_string(Status s) noexcept;

struct Source {
    std::string kind;       // "factory" | "custom" | "" (none)
    std::string preset;     // factory name
    std::string id;         // custom id
    std::string name;       // custom name at the time
};

struct Preset {
    std::string id;
    std::string name;
    std::string description;
    std::string created;
    std::string modified;
    std::uint64_t revision{0};
    Source source;
    std::uint32_t created_rate{0};
    control::ChainConfig config;
    bool upgraded{false};
    std::vector<std::string> warnings;   // rate-dependent validity
    control::json::Value raw;            // the whole document (unknown members kept)
};

// A parameter introduced after schema 1: files older than `since_schema`
// get its default. Empty in schema 1.
struct AddedParameter {
    const char* id;
    int since_schema;
};
[[nodiscard]] std::span<const AddedParameter> added_parameters() noexcept;

struct ParseResult {
    Status status{Status::invalid};
    std::string error;
};

// Parses and validates a preset file. `expected_id` (the file name stem) must
// equal "id" unless empty. Validation: strict JSON, format, schema, id, name
// rules, description, every parameter (parse_parameter_set, complete) and
// check_config(c, 0). Rate-dependent problems become warnings.
[[nodiscard]]
ParseResult parse_preset(std::string_view text, std::string_view expected_id, Preset& out,
                         std::span<const AddedParameter> added = added_parameters());

// Serialises `p` in the current schema on top of p.raw (unknown members kept, known
// members replaced in place or appended in canonical order). Ends with "\n".
[[nodiscard]] std::string serialize(const Preset& p);

// Name rules: trimmed, 1..64 code points, valid UTF-8, no control
// characters, not a reserved name (neutral, demo, unsaved). Returns "" or
// the reason.
[[nodiscard]] std::string validate_name(std::string_view trimmed_name);
[[nodiscard]] std::string trim(std::string_view s);
[[nodiscard]] bool same_name(std::string_view a, std::string_view b) noexcept;   // ASCII case-insensitive

[[nodiscard]] bool valid_id(std::string_view id) noexcept;   // 32 lowercase hex
[[nodiscard]] std::string new_id();
[[nodiscard]] std::string now_utc();

// "not valid at 44100 Hz: ..." for 44.1, 48 and 96 kHz.
[[nodiscard]] std::vector<std::string> rate_warnings(const control::ChainConfig& c);

// Factory presets ("neutral", "demo"): their complete configuration.
[[nodiscard]] bool is_factory(std::string_view name) noexcept;
[[nodiscard]] std::optional<control::ChainConfig> factory_config(std::string_view name);

// Startup selection: "neutral" | "demo" | "custom:<id>".
struct Selection {
    std::string kind;   // "factory" | "custom"
    std::string name;   // factory name, or custom id
    [[nodiscard]] std::string text() const { return kind == "custom" ? "custom:" + name : name; }
};
[[nodiscard]] std::optional<Selection> parse_selection(std::string_view text);
[[nodiscard]] std::string serialize_startup(const Selection& s);
// Parses startup.json; "" or the reason.
[[nodiscard]] std::string parse_startup(std::string_view text, Selection& out);

} // namespace ciayn::presets
