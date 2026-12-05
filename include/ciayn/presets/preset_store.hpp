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
//   * startup resolution (the engine) reads under a shared lock.
//
// Deleting the startup preset first moves startup.json to a replacement,
// then unlinks the preset; a failed unlink restores the old selection. So
// startup.json never names a missing preset, even after a crash.

#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/preset_file.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace ciayn::presets {

struct OpResult {
    bool ok{true};
    std::string code;      // not_found | invalid_value | conflict | exists | factory_immutable |
                           // incompatible | io_error | insecure_path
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

// What the engine starts with.
struct Resolved {
    std::string requested;   // "startup", "neutral", "custom:<id>", ...
    std::string loaded;      // "neutral" | "demo" | "custom:<id>"
    bool custom{false};
    Preset preset;           // when custom
    control::ChainConfig config;
    std::string error;       // non-empty: fell back to neutral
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
    // "custom:<id>" under a shared lock (at most 500 ms; then without it).
    // Never fails: on any problem returns neutral with `error`.
    [[nodiscard]] Resolved resolve(const std::string& requested) const;

    // ---- test hooks ---------------------------------------------------
    struct Faults {
        control::WriteFault preset_write;    // create / update / rename / duplicate
        control::WriteFault startup_write;   // set_startup and the remove() step
        control::WriteFault startup_restore; // remove(): restoring after a failed unlink
        bool fail_unlink{false};             // remove(): unlink fails (EIO)
        bool crash_before_unlink{false};     // remove(): "dies" after the startup write
    };
    Faults faults;

private:
    OpResult check_name_free(const std::string& name, const std::string& except_id) const;
    OpResult write_preset(const Preset& p, bool create);
    OpResult lock_exclusive(control::DirLock& lock) const;

    control::Fd dir_;
    std::string path_;
    control::Identity identity_{control::Identity::current()};
};

} // namespace ciayn::presets
