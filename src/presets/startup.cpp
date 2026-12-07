// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/presets/startup.hpp>

#include <ciayn/presets/preset_store.hpp>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace ciayn::presets {

bool valid_preset_request(const std::string& request)
{
    if (request == "neutral" || request == "demo" || request == "startup")
        return true;
    return request.rfind("custom:", 0) == 0 && valid_id(request.substr(7));
}

StartupLoad load_startup(const std::string& request, const std::string& dir_arg,
                         std::chrono::milliseconds busy_limit, std::chrono::milliseconds busy_round)
{
    StartupLoad out;
    out.report.present = true;
    out.report.requested = request;
    out.dir = dir_arg.empty() ? PresetStore::default_dir() : dir_arg;

    PresetStore store;
    std::string open_error;
    bool absent = out.dir.empty();
    if (!out.dir.empty()) {
        const OpResult o = store.open(out.dir, false);
        if (o.ok) {
            const int fd = ::fcntl(store.dir_fd(), F_DUPFD_CLOEXEC, 0);
            if (fd >= 0)
                out.preset_dir = control::Fd(fd);
        } else if (o.code == "not_found") {
            absent = true;
        } else {
            open_error = o.message;
        }
    }
    // No preset directory yet (nothing saved): "startup" is neutral, as
    // with a missing startup.json.
    if (absent && request == "startup") {
        out.config = *factory_config("neutral");
        out.report.loaded = "neutral";
        out.identity = control::PresetIdentity::factory("neutral");
        return out;
    }
    // Never read the library while a writer (a restore) holds it: wait in
    // locked rounds, at most busy_limit, then start neutral (M18 §4.3).
    Resolved r = store.resolve(request, busy_round);
    const auto give_up = std::chrono::steady_clock::now() + busy_limit;
    bool logged = false;
    while (r.busy && std::chrono::steady_clock::now() < give_up) {
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "ciayn: preset library busy, waiting\n");
        }
        r = store.resolve(request, busy_round);
    }
    if (r.busy)
        r.error = "preset library busy (a restore is in progress); started with Neutral";
    if (!r.error.empty() && !open_error.empty())
        r.error = "preset directory " + out.dir + ": " + open_error;
    out.config = r.config;
    out.report.loaded = r.loaded;
    out.report.error = r.error;
    if (r.custom)
        out.identity = control::PresetIdentity::custom(r.preset.id, r.preset.name, r.preset.revision);
    else
        out.identity = control::PresetIdentity::factory(r.loaded);
    return out;
}

std::string describe_start(const StartupLoad& s)
{
    if (s.identity.source == control::PresetIdentity::Source::custom)
        return "'" + s.identity.name + "' (custom:" + s.identity.id + ")";
    return s.identity.name;
}

} // namespace ciayn::presets
