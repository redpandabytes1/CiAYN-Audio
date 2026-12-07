// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Parameter registry of the runtime control API (protocol v1).
//
// Every controllable value has a stable id ("<effect>.<name>"), a type, a
// unit, an inclusive range, a default and a class:
//   live         takes effect at the next audio cycle (no ramp needed)
//   live_ramped  takes effect over a short ramp/crossfade (click-free)
//   reconfigure  needs a short quiescent re-prepare (opt-in:
//                allow_reconfigure), e.g. buffer sizes or latency change
//   read_only    reported only
// Ranges are the DSP core's own validation limits; values outside are
// rejected, never clamped.

#include <ciayn/dsp/effect_chain.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ciayn::control {

enum class ParamClass { live, live_ramped, reconfigure, read_only };
// boolean (v1.1): JSON true/false; held as ParamValue::number 1 / 0.
enum class ParamType { number, integer, bands, boolean };
// Machine-readable value constraint beyond the range (protocol metadata
// "parity"); clients validate from this, never from description text.
enum class ParamParity : std::uint8_t { none, odd, even };

[[nodiscard]] const char* to_string(ParamClass c) noexcept;
[[nodiscard]] const char* to_string(ParamType t) noexcept;
[[nodiscard]] const char* to_string(ParamParity p) noexcept;

enum class ParamId : std::uint8_t {
    eq_bands,
    eq_kaiser_beta,
    eq_tap_count,
    clarity_intensity,
    clarity_presence_boost,
    clarity_detail_boost,
    clarity_sensitivity,
    clarity_attack,
    clarity_release,
    surround_width,
    surround_depth,
    reverb_room_size,
    reverb_decay,
    reverb_damping,
    reverb_pre_delay,
    reverb_wet,
    reverb_dry,
    reverb_width,
    limiter_ceiling,
    limiter_lookahead,
    limiter_release,
    // v1.1 effect switches (ChainConfig::enabled)
    eq_enabled,
    clarity_enabled,
    surround_enabled,
    reverb_enabled,
    limiter_enabled,
    // v1.1 limiter output and surround extensions
    limiter_output_gain,
    limiter_output_pan,
    surround_delay,
    surround_reverse,
    surround_mix,
    surround_lp_cutoff,
    count,
};

inline constexpr std::size_t param_count = static_cast<std::size_t>(ParamId::count);

// Supersession / crediting key: equalizer.bands and equalizer.kaiser_beta
// form one group (they are designed together).
enum class CreditKey : std::uint8_t {};
[[nodiscard]] CreditKey credit_key(ParamId id) noexcept;
[[nodiscard]] std::string credit_name(CreditKey key);

struct ParamInfo {
    ParamId id;
    const char* name;
    ParamType type;
    const char* unit;
    double min;
    double max;
    ParamClass cls;
    double ramp_ms;          // 0 if none
    const char* group;       // "equalizer.design" for the EQ design pair, else ""
    const char* description; // human-readable only: never a source of constraints
    // Structured constraints, published by get_parameters. check_value()
    // enforces exactly type, range, step and parity; check_config()
    // enforces max_rate_fraction at the prepared rate.
    double step{0.0};                     // > 0: value = min + k * step (integers: 1)
    ParamParity parity{ParamParity::none};
    double max_rate_fraction{0.0};        // > 0: value < fraction * sample rate
    // v1.1: a value outside [min, max] that means "off" (published as
    // "off_value"); accepted exactly, in addition to the range.
    bool has_off_value{false};
    double off_value{0.0};
};

[[nodiscard]] const std::array<ParamInfo, param_count>& parameter_table() noexcept;
[[nodiscard]] const ParamInfo& info(ParamId id) noexcept;
[[nodiscard]] std::optional<ParamId> find_parameter(std::string_view name) noexcept;

// A parameter value: a number, or a band list (equalizer.bands).
struct ParamValue {
    double number{0.0};
    std::vector<dsp::EqBand> bands;

    friend bool operator==(const ParamValue& a, const ParamValue& b)
    {
        if (a.bands.size() != b.bands.size() || a.number != b.number)
            return false;
        for (std::size_t i = 0; i < a.bands.size(); ++i)
            if (a.bands[i].frequency_hz != b.bands[i].frequency_hz
                || a.bands[i].gain_db != b.bands[i].gain_db
                || a.bands[i].bandwidth_octaves != b.bands[i].bandwidth_octaves)
                return false;
        return true;
    }
};

// Stable key of an effect stage: the parameter id prefix ("equalizer",
// "clarity", "surround", "reverb", "limiter"); used by get_status "stages".
[[nodiscard]] const char* stage_key(dsp::EffectStage stage) noexcept;

// The switch parameter of an effect stage, and the reverse.
[[nodiscard]] ParamId enabled_param(dsp::EffectStage stage) noexcept;
[[nodiscard]] std::optional<dsp::EffectStage> enabled_stage(ParamId id) noexcept;

// The configuration of all five effects (the "desired state").
struct ChainConfig {
    dsp::FirEqualizerConfig equalizer;
    dsp::ClarityConfig clarity;
    dsp::DifferentialSurroundConfig surround;
    dsp::ReverbConfig reverb;
    dsp::MasterLimiterConfig limiter;
    // v1.1 effect switches, indexed by dsp::EffectStage. A switched-off
    // effect keeps its configuration; the chain skips it.
    std::array<bool, dsp::effect_stage_count> enabled{true, true, true, true, true};

    // Reads the chain's stored configuration (control thread).
    [[nodiscard]] static ChainConfig from(const dsp::EffectChain& chain);
    // Stores it into the chain (set_config on every effect, then the
    // configured switch states; both take effect at the next prepare and
    // are safe while the engine runs). Returns the name of the first effect that rejected it, or
    // nullptr.
    const char* store(dsp::EffectChain& chain) const;
};

[[nodiscard]] ParamValue get_value(const ChainConfig& c, ParamId id);
void set_value(ChainConfig& c, ParamId id, const ParamValue& v);
[[nodiscard]] ParamValue default_value(ParamId id);

// Range check of one value (type, finiteness, range, odd tap count, band
// count, per-band ranges). Returns an empty string or the reason.
[[nodiscard]] std::string check_value(ParamId id, const ParamValue& v);

// Whole-configuration check (sample-rate independent, plus rate-dependent
// checks when sample_rate != 0: FIR Nyquist/combined gain, reverb damping
// below 0.45 fs and its 4 MiB limit, limiter lookahead). Returns an empty
// string or the reason (with the effect name).
[[nodiscard]] std::string check_config(const ChainConfig& c, std::uint32_t sample_rate);

} // namespace ciayn::control
