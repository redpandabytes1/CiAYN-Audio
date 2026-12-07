// SPDX-License-Identifier: GPL-3.0-or-later
// ciayn-preset-info - describes a CiAYN preset as JSON (Milestone 14).
//
// Builds an OFFLINE EffectChain in this short-lived process with the same
// backend::apply_preset() that ciayn-audio uses, prepares it at the given
// rate and reports the effects' actual configuration and derived values
// (latencies, clarity bands, surround break frequencies, reverb pre-delay,
// limiter ceiling, and the FIR magnitude response computed from the real
// coefficients). It never talks to a running ciayn-audio process and uses
// only the engine libraries (no Qt, no PipeWire), so it builds in every
// configuration.
//
// Usage: ciayn-preset-info [--preset neutral|demo] [--rate HZ] [--values JSON]
//
// --values (M16): a JSON object {"<parameter id>": value, ...} in the
// get_parameters format (numbers; equalizer.bands as an array of
// {frequency_hz, gain_db, bandwidth_octaves}), applied on top of the preset
// with the runtime-control registry's own validation. The GUI passes the
// running engine's values in effect, so its derived figures (FIR response,
// clarity bands, ...) describe the actual configuration, not only presets.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/json.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/dsp/effect_chain.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numbers>
#include <string>
#include <vector>

#ifndef CIAYN_VERSION
#define CIAYN_VERSION "unknown"
#endif

namespace {

using ciayn::backend::Preset;
using ciayn::dsp::EffectChain;
using ciayn::dsp::EffectStage;

constexpr std::uint32_t kMaxFrames = 1024;
constexpr int kResponsePoints = 160;

// Finite JSON number (JSON has no inf/nan).
std::string num(double v)
{
    if (!std::isfinite(v))
        v = 0.0;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
}

std::string boolean(bool v) { return v ? "true" : "false"; }

// |H(f)| in dB of a real FIR at frequency hz (direct evaluation).
double fir_db(const std::vector<double>& h, double hz, double rate)
{
    const double w = 2.0 * std::numbers::pi * hz / rate;
    double re = 0.0;
    double im = 0.0;
    for (std::size_t n = 0; n < h.size(); ++n) {
        re += h[n] * std::cos(w * static_cast<double>(n));
        im -= h[n] * std::sin(w * static_cast<double>(n));
    }
    const double mag = std::sqrt(re * re + im * im);
    return std::max(-120.0, 20.0 * std::log10(std::max(mag, 1e-12)));
}

std::string equalizer_json(const EffectChain& chain, double rate)
{
    const auto& eq = chain.equalizer();
    const auto& cfg = eq.config();
    std::string s = "{\"active\": " + boolean(!cfg.bands.empty())
                    + ", \"tap_count\": " + std::to_string(cfg.tap_count)
                    + ", \"kaiser_beta\": " + num(cfg.kaiser_beta)
                    + ", \"latency_samples\": " + std::to_string(eq.latency_samples())
                    + ", \"bands\": [";
    for (std::size_t i = 0; i < cfg.bands.size(); ++i) {
        const auto& b = cfg.bands[i];
        s += (i ? ", " : "") + std::string("{\"frequency_hz\": ") + num(b.frequency_hz)
             + ", \"gain_db\": " + num(b.gain_db)
             + ", \"bandwidth_octaves\": " + num(b.bandwidth_octaves) + "}";
    }
    s += "], \"response\": [";
    const auto coeffs = eq.coefficients();
    const std::vector<double> h(coeffs.begin(), coeffs.end());
    const double lo = 20.0;
    const double hi = std::min(20000.0, 0.49 * rate);
    for (int i = 0; i < kResponsePoints && !h.empty(); ++i) {
        const double f = lo * std::pow(hi / lo, static_cast<double>(i) / (kResponsePoints - 1));
        s += (i ? ", " : "") + std::string("[") + num(f) + ", " + num(fir_db(h, f, rate)) + "]";
    }
    return s + "]}";
}

std::string clarity_json(const EffectChain& chain)
{
    const auto& c = chain.clarity();
    const auto& cfg = c.config();
    std::string s = "{\"active\": " + boolean(!c.is_bypassed())
                    + ", \"intensity\": " + num(cfg.intensity)
                    + ", \"presence_boost_db\": " + num(cfg.presence_boost_db)
                    + ", \"detail_boost_db\": " + num(cfg.detail_boost_db)
                    + ", \"masking_sensitivity\": " + num(cfg.masking_sensitivity)
                    + ", \"attack_ms\": " + num(cfg.attack_ms)
                    + ", \"release_ms\": " + num(cfg.release_ms)
                    + ", \"threshold_db\": " + num(c.threshold_db())
                    + ", \"latency_samples\": " + std::to_string(c.latency_samples())
                    + ", \"bands\": [";
    // Band order of ClarityEnhancer::bands(): low-mid (detector only),
    // presence, detail.
    const char* names[] = {"low_mid", "presence", "detail"};
    const char* roles[] = {"detector", "enhanced", "enhanced"};
    const double boosts[] = {0.0, cfg.presence_boost_db, cfg.detail_boost_db};
    const auto& bands = c.bands();
    for (std::size_t i = 0; i < bands.size() && i < 3; ++i) {
        const double fc = bands[i].centre_hz;
        const double q = bands[i].q;
        // Edges: hi - lo = fc / q and lo * hi = fc^2.
        const double bw = q > 0.0 ? fc / q : 0.0;
        const double lo = (-bw + std::sqrt(bw * bw + 4.0 * fc * fc)) / 2.0;
        // Largest gain at the band centre (full masking):
        // 1 + intensity * (10^(dB/20) - 1), in dB.
        const double peak = 1.0 + cfg.intensity * (std::pow(10.0, boosts[i] / 20.0) - 1.0);
        s += (i ? ", " : "") + std::string("{\"name\": \"") + names[i] + "\", \"role\": \""
             + roles[i] + "\", \"centre_hz\": " + num(fc) + ", \"q\": " + num(q)
             + ", \"lower_hz\": " + num(lo) + ", \"upper_hz\": " + num(lo + bw)
             + ", \"boost_db\": " + num(boosts[i])
             + ", \"max_effective_boost_db\": " + num(20.0 * std::log10(peak)) + "}";
    }
    return s + "]}";
}

std::string surround_json(const EffectChain& chain)
{
    const auto& sr = chain.surround();
    const auto& cfg = sr.config();
    std::string s = "{\"active\": " + boolean(!sr.is_bypassed())
                    + ", \"width\": " + num(cfg.width) + ", \"depth\": " + num(cfg.depth)
                    + ", \"delay_ms\": " + num(cfg.delay_ms)
                    + ", \"delay_samples\": " + std::to_string(sr.delay_frames())
                    + ", \"reverse\": " + boolean(cfg.reverse) + ", \"mix\": " + num(cfg.mix)
                    + ", \"lp_cutoff_hz\": " + num(cfg.lp_cutoff_hz)
                    + ", \"allpass_active\": " + boolean(sr.allpass_active())
                    + ", \"latency_samples\": " + std::to_string(sr.latency_samples())
                    + ", \"break_frequencies_hz\": [";
    const auto& br = sr.break_frequencies();
    for (std::size_t i = 0; i < br.size(); ++i)
        s += (i ? ", " : "") + num(br[i]);
    return s + "]}";
}

std::string reverb_json(const EffectChain& chain)
{
    const auto& r = chain.reverb();
    const auto& cfg = r.config();
    return "{\"active\": " + boolean(!r.is_bypassed())
           + ", \"room_size\": " + num(cfg.room_size)
           + ", \"decay_time_seconds\": " + num(cfg.decay_time_seconds)
           + ", \"damping_frequency_hz\": " + num(cfg.damping_frequency_hz)
           + ", \"pre_delay_ms\": " + num(cfg.pre_delay_ms)
           + ", \"pre_delay_samples\": " + std::to_string(r.pre_delay_samples())
           + ", \"wet\": " + num(cfg.wet) + ", \"dry\": " + num(cfg.dry)
           + ", \"stereo_width\": " + num(cfg.stereo_width)
           + ", \"latency_samples\": " + std::to_string(r.latency_samples())
           + ", \"memory_bytes\": " + std::to_string(r.memory_bytes()) + "}";
}

std::string limiter_json(const EffectChain& chain)
{
    const auto& l = chain.limiter();
    const auto& cfg = l.config();
    return "{\"active\": true, \"ceiling_db\": " + num(cfg.ceiling_db)
           + ", \"ceiling_linear\": " + num(l.ceiling_linear())
           + ", \"lookahead_ms\": " + num(cfg.lookahead_ms)
           + ", \"release_ms\": " + num(cfg.release_ms)
           + ", \"output_gain_db\": " + num(cfg.output_gain_db)
           + ", \"output_pan\": " + num(cfg.output_pan)
           + ", \"latency_samples\": " + std::to_string(l.latency_samples()) + "}";
}

// v1.1: adds the effect switch ("enabled"); a switched-off effect is
// reported inactive, whatever its settings.
std::string with_switch(const EffectChain& chain, ciayn::dsp::EffectStage stage, std::string json)
{
    const bool enabled = chain.is_enabled(stage);
    const std::string on = "{\"active\": true";
    if (!enabled && json.compare(0, on.size(), on) == 0)
        json.replace(0, on.size(), "{\"active\": false");
    json.insert(1, std::string("\"enabled\": ") + (enabled ? "true" : "false") + ", ");
    return json;
}

int usage(const char* argv0)
{
    std::fprintf(stderr, "Usage: %s [--preset neutral|demo] [--rate HZ] [--values JSON] | --version\n", argv0);
    return 2;
}

// Applies --values to the chain's stored configuration. Returns an error
// text, or an empty string on success.
std::string apply_values(EffectChain& chain, const std::string& text, std::uint32_t rate)
{
    namespace control = ciayn::control;
    control::json::Value obj;
    control::json::ParseError perr;
    if (!control::json::parse(text, obj, perr) || !obj.is_object())
        return "--values must be a JSON object";
    control::ChainConfig cfg = control::ChainConfig::from(chain);
    if (auto e = control::parse_parameter_set(obj, false, cfg))
        return e->message;
    if (const std::string why = control::check_config(cfg, rate); !why.empty())
        return why;
    if (const char* stage = cfg.store(chain); stage != nullptr)
        return std::string("rejected by ") + stage;
    return {};
}

} // namespace

int main(int argc, char** argv)
{
    Preset preset = Preset::neutral;
    unsigned long rate = 48000;
    const char* values = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--version") == 0) {
            std::printf("ciayn-preset-info %s\n", CIAYN_VERSION);
            return 0;
        }
        if (std::strcmp(argv[i], "--preset") == 0 && i + 1 < argc) {
            if (!ciayn::backend::parse_preset(argv[++i], preset))
                return usage(argv[0]);
        } else if (std::strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            char* end = nullptr;
            rate = std::strtoul(argv[++i], &end, 10);
            if (end == nullptr || *end != '\0' || rate < 8000 || rate > 384000)
                return usage(argv[0]);
        } else if (std::strcmp(argv[i], "--values") == 0 && i + 1 < argc) {
            values = argv[++i];
        } else if (std::strcmp(argv[i], "--json") == 0) {
            // JSON is the only output format; accepted for clarity.
        } else {
            return usage(argv[0]);
        }
    }

    EffectChain chain;
    if (!ciayn::backend::apply_preset(chain, preset)) {
        std::fprintf(stderr, "preset rejected\n");
        return 1;
    }
    const auto sample_rate = static_cast<std::uint32_t>(rate);
    if (values != nullptr) {
        if (const std::string why = apply_values(chain, values, sample_rate); !why.empty()) {
            std::fprintf(stderr, "invalid --values: %s\n", why.c_str());
            return 2;
        }
    }
    if (!chain.prepare(sample_rate, kMaxFrames)) {
        std::fprintf(stderr, "cannot prepare the effect chain at %u Hz (%s)\n", sample_rate,
                     ciayn::dsp::to_string(chain.failed_stage()));
        return 1;
    }
    const double r = static_cast<double>(sample_rate);
    const std::uint32_t latency = chain.latency_samples();
    std::printf("{\"preset\": \"%s\", %s\"sample_rate\": %u, \"latency_samples\": %u, "
                "\"latency_ms\": %s, \"effects\": {\"equalizer\": %s, \"clarity\": %s, "
                "\"surround\": %s, \"reverb\": %s, \"limiter\": %s}}\n",
                ciayn::backend::to_string(preset), values != nullptr ? "\"values_applied\": true, " : "",
                sample_rate, latency,
                num(1000.0 * latency / r).c_str(),
                with_switch(chain, EffectStage::equalizer, equalizer_json(chain, r)).c_str(),
                with_switch(chain, EffectStage::clarity, clarity_json(chain)).c_str(),
                with_switch(chain, EffectStage::surround, surround_json(chain)).c_str(),
                with_switch(chain, EffectStage::reverb, reverb_json(chain)).c_str(),
                with_switch(chain, EffectStage::limiter, limiter_json(chain)).c_str());
    return 0;
}
