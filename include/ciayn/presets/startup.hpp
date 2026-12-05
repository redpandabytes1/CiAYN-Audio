#pragma once

// Engine start-up configuration (M17 §4): resolves --preset
// neutral|demo|startup|custom:<id> against the preset directory before the
// first prepare. Never fails for "startup": a missing, corrupt or
// incompatible preset falls back to neutral with an error for get_status.

#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/control/secure_dir.hpp>

#include <string>

namespace ciayn::presets {

// True for neutral, demo, startup and custom:<32 hex>.
[[nodiscard]] bool valid_preset_request(const std::string& request);

struct StartupLoad {
    control::ChainConfig config;
    control::PresetIdentity identity;
    control::StartupReport report;   // always present
    control::Fd preset_dir;          // for the controller's self-check (may be invalid)
    std::string dir;                 // the preset directory used ("" if none)
    [[nodiscard]] bool failed() const noexcept { return !report.error.empty(); }
};

// `dir` empty: PresetStore::default_dir(). The directory is never created
// here.
[[nodiscard]] StartupLoad load_startup(const std::string& request, const std::string& dir);

// For the start-up banner: "neutral", "demo" or "'Name' (custom:<id>)".
[[nodiscard]] std::string describe_start(const StartupLoad& s);

} // namespace ciayn::presets
