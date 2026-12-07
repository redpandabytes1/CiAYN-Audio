// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/parameters.hpp>

#include <cmath>
#include <sstream>

namespace ciayn::control {

using namespace ciayn::dsp;

const char* to_string(ParamClass c) noexcept
{
    switch (c) {
    case ParamClass::live:        return "live";
    case ParamClass::live_ramped: return "live_ramped";
    case ParamClass::reconfigure: return "reconfigure";
    case ParamClass::read_only:   return "read_only";
    }
    return "unknown";
}

const char* to_string(ParamType t) noexcept
{
    switch (t) {
    case ParamType::number:  return "number";
    case ParamType::integer: return "integer";
    case ParamType::bands:   return "bands";
    case ParamType::boolean: return "boolean";
    }
    return "unknown";
}

const char* to_string(ParamParity p) noexcept
{
    switch (p) {
    case ParamParity::none: return "none";
    case ParamParity::odd:  return "odd";
    case ParamParity::even: return "even";
    }
    return "unknown";
}

namespace {

using FC = FirEqualizerConfig;
using CC = ClarityConfig;
using SC = DifferentialSurroundConfig;
using RC = ReverbConfig;
using LC = MasterLimiterConfig;

constexpr std::array<ParamInfo, param_count> table{{
    {ParamId::eq_bands, "equalizer.bands", ParamType::bands, "", 0, double(FC::max_bands),
     ParamClass::live_ramped, eq_crossfade_ms, "equalizer.design",
     "EQ bands [{frequency_hz, gain_db, bandwidth_octaves}]; redesigned off the audio thread, "
     "20 ms crossfade"},
    {ParamId::eq_kaiser_beta, "equalizer.kaiser_beta", ParamType::number, "", 0, FC::max_kaiser_beta,
     ParamClass::live_ramped, eq_crossfade_ms, "equalizer.design", "Kaiser window beta"},
    {ParamId::eq_tap_count, "equalizer.tap_count", ParamType::integer, "taps",
     double(FC::min_tap_count), double(FC::max_tap_count), ParamClass::reconfigure, 0, "",
     "FIR length (odd); latency = (taps - 1) / 2 samples", 1.0, ParamParity::odd},
    {ParamId::clarity_intensity, "clarity.intensity", ParamType::number, "", CC::min_intensity,
     CC::max_intensity, ParamClass::live_ramped, clarity_boost_ramp_ms, "", "0 = exact bypass"},
    {ParamId::clarity_presence_boost, "clarity.presence_boost_db", ParamType::number, "dB",
     CC::min_presence_db, CC::max_presence_db, ParamClass::live_ramped, clarity_boost_ramp_ms, "",
     "maximum presence boost"},
    {ParamId::clarity_detail_boost, "clarity.detail_boost_db", ParamType::number, "dB",
     CC::min_detail_db, CC::max_detail_db, ParamClass::live_ramped, clarity_boost_ramp_ms, "",
     "maximum detail boost"},
    {ParamId::clarity_sensitivity, "clarity.masking_sensitivity", ParamType::number, "",
     CC::min_sensitivity, CC::max_sensitivity, ParamClass::live, 0, "", "detector sensitivity"},
    {ParamId::clarity_attack, "clarity.attack_ms", ParamType::number, "ms", CC::min_attack_ms,
     CC::max_attack_ms, ParamClass::live, 0, "", "detector attack"},
    {ParamId::clarity_release, "clarity.release_ms", ParamType::number, "ms", CC::min_release_ms,
     CC::max_release_ms, ParamClass::live, 0, "", "detector release"},
    {ParamId::surround_width, "surround.width", ParamType::number, "", SC::min_width, SC::max_width,
     ParamClass::live_ramped, surround_width_ramp_ms, "", "side gain; 1 = unchanged"},
    {ParamId::surround_depth, "surround.depth", ParamType::number, "", SC::min_depth, SC::max_depth,
     ParamClass::live_ramped, surround_depth_ramp_ms, "", "all-pass decorrelation depth"},
    {ParamId::reverb_room_size, "reverb.room_size", ParamType::number, "", RC::min_room_size,
     RC::max_room_size, ParamClass::reconfigure, 0, "", "scales delay lengths (buffer sizes)"},
    {ParamId::reverb_decay, "reverb.decay_time_seconds", ParamType::number, "s",
     RC::min_decay_seconds, RC::max_decay_seconds, ParamClass::live_ramped, reverb_decay_ramp_ms, "",
     "RT60 design target"},
    {ParamId::reverb_damping, "reverb.damping_frequency_hz", ParamType::number, "Hz",
     RC::min_damping_hz, RC::max_damping_hz, ParamClass::live_ramped, reverb_decay_ramp_ms, "",
     "high-frequency damping (< 0.45 x sample rate)", 0.0, ParamParity::none, RC::max_damping_fraction},
    {ParamId::reverb_pre_delay, "reverb.pre_delay_ms", ParamType::number, "ms", RC::min_pre_delay_ms,
     RC::max_pre_delay_ms, ParamClass::reconfigure, 0, "", "pre-delay (buffer size)"},
    {ParamId::reverb_wet, "reverb.wet", ParamType::number, "", RC::min_level, RC::max_level,
     ParamClass::live_ramped, reverb_mix_ramp_ms, "", "0 = no reverb"},
    {ParamId::reverb_dry, "reverb.dry", ParamType::number, "", RC::min_level, RC::max_level,
     ParamClass::live_ramped, reverb_mix_ramp_ms, "", "dry level"},
    {ParamId::reverb_width, "reverb.stereo_width", ParamType::number, "", RC::min_width,
     RC::max_width, ParamClass::live_ramped, reverb_mix_ramp_ms, "", "wet stereo width"},
    {ParamId::limiter_ceiling, "limiter.ceiling_db", ParamType::number, "dBFS", LC::min_ceiling_db,
     LC::max_ceiling_db, ParamClass::live_ramped, limiter_ceiling_ramp_ms, "",
     "sample-peak ceiling"},
    {ParamId::limiter_lookahead, "limiter.lookahead_ms", ParamType::number, "ms",
     LC::min_lookahead_ms, LC::max_lookahead_ms, ParamClass::reconfigure, 0, "",
     "lookahead = added latency"},
    {ParamId::limiter_release, "limiter.release_ms", ParamType::number, "ms", LC::min_release_ms,
     LC::max_release_ms, ParamClass::live, 0, "", "release time constant"},
    // v1.1 effect switches: off = the effect is skipped and replaced by a
    // delay of its latency (constant chain latency); click-free 20 ms
    // crossfade, re-armed on.
    {ParamId::eq_enabled, "equalizer.enabled", ParamType::boolean, "", 0, 1, ParamClass::live_ramped,
     stage_switch_ramp_ms, "", "effect on/off (off: skipped, latency kept)"},
    {ParamId::clarity_enabled, "clarity.enabled", ParamType::boolean, "", 0, 1, ParamClass::live_ramped,
     stage_switch_ramp_ms, "", "effect on/off (off: skipped)"},
    {ParamId::surround_enabled, "surround.enabled", ParamType::boolean, "", 0, 1, ParamClass::live_ramped,
     stage_switch_ramp_ms, "", "effect on/off (off: skipped)"},
    {ParamId::reverb_enabled, "reverb.enabled", ParamType::boolean, "", 0, 1, ParamClass::live_ramped,
     stage_switch_ramp_ms, "", "effect on/off (off: skipped; no stale tail when switched on)"},
    {ParamId::limiter_enabled, "limiter.enabled", ParamType::boolean, "", 0, 1, ParamClass::live_ramped,
     stage_switch_ramp_ms, "", "effect on/off (off: no peak limiting; latency kept)"},
    // v1.1 limiter output: before the peak detector, so the ceiling bounds it.
    {ParamId::limiter_output_gain, "limiter.output_gain_db", ParamType::number, "dB", LC::min_output_gain_db,
     LC::max_output_gain_db, ParamClass::live_ramped, limiter_output_ramp_ms, "",
     "output gain, applied before limiting (the ceiling still holds)"},
    {ParamId::limiter_output_pan, "limiter.output_pan", ParamType::number, "", LC::min_output_pan,
     LC::max_output_pan, ParamClass::live_ramped, limiter_output_ramp_ms, "",
     "balance: -1 = left only, 0 = centre (unchanged), 1 = right only"},
    // v1.1 surround extensions (side path only; L + R is never changed).
    {ParamId::surround_delay, "surround.delay_ms", ParamType::number, "ms", SC::min_delay_ms,
     SC::max_delay_ms, ParamClass::live_ramped, surround_extra_ramp_ms, "",
     "delay of the processed side (whole samples)"},
    {ParamId::surround_reverse, "surround.reverse", ParamType::boolean, "", 0, 1, ParamClass::live_ramped,
     surround_extra_ramp_ms, "", "inverts the processed side (swaps the stereo image; centre kept)"},
    {ParamId::surround_mix, "surround.mix", ParamType::number, "", SC::min_mix, SC::max_mix,
     ParamClass::live_ramped, surround_extra_ramp_ms, "", "wet/dry: 0 = unprocessed, 1 = fully processed"},
    {ParamId::surround_lp_cutoff, "surround.lp_cutoff_hz", ParamType::number, "Hz", SC::min_lp_cutoff_hz,
     SC::max_lp_cutoff_hz, ParamClass::live_ramped, surround_lp_ramp_ms, "",
     "low-pass on the processed side (< 0.45 x sample rate); 0 = off", 0.0, ParamParity::none,
     SC::max_lp_fraction, true, SC::lp_off},
}};

bool finite_in(double v, double lo, double hi) noexcept
{
    return std::isfinite(v) && v >= lo && v <= hi;
}

std::string num(double v)
{
    std::ostringstream o;
    o << v;
    return o.str();
}

} // namespace

const std::array<ParamInfo, param_count>& parameter_table() noexcept
{
    return table;
}

const ParamInfo& info(ParamId id) noexcept
{
    return table[static_cast<std::size_t>(id)];
}

std::optional<ParamId> find_parameter(std::string_view name) noexcept
{
    for (const auto& p : table)
        if (name == p.name)
            return p.id;
    return std::nullopt;
}

CreditKey credit_key(ParamId id) noexcept
{
    if (id == ParamId::eq_kaiser_beta)
        id = ParamId::eq_bands;
    return static_cast<CreditKey>(id);
}

std::string credit_name(CreditKey key)
{
    const auto id = static_cast<ParamId>(key);
    if (id == ParamId::eq_bands)
        return "equalizer.design";
    return info(id).name;
}

const char* stage_key(EffectStage stage) noexcept
{
    static constexpr std::array<const char*, effect_stage_count> keys{
        "equalizer", "clarity", "surround", "reverb", "limiter"};
    const auto i = static_cast<std::size_t>(stage);
    return i < keys.size() ? keys[i] : "unknown";
}

ParamId enabled_param(EffectStage stage) noexcept
{
    return static_cast<ParamId>(static_cast<std::size_t>(ParamId::eq_enabled)
                                + static_cast<std::size_t>(stage));
}

std::optional<EffectStage> enabled_stage(ParamId id) noexcept
{
    const auto i = static_cast<std::size_t>(id);
    const auto first = static_cast<std::size_t>(ParamId::eq_enabled);
    if (i < first || i >= first + effect_stage_count)
        return std::nullopt;
    return static_cast<EffectStage>(i - first);
}

ChainConfig ChainConfig::from(const EffectChain& chain)
{
    ChainConfig c;
    c.equalizer = chain.equalizer().config();
    c.clarity = chain.clarity().config();
    c.surround = chain.surround().config();
    c.reverb = chain.reverb().config();
    c.limiter = chain.limiter().config();
    for (std::size_t i = 0; i < effect_stage_count; ++i)
        c.enabled[i] = chain.is_enabled(static_cast<EffectStage>(i));
    return c;
}

const char* ChainConfig::store(EffectChain& chain) const
{
    if (chain.equalizer().set_config(equalizer) != FirEqError::none)
        return "equalizer";
    if (chain.clarity().set_config(clarity) != ClarityError::none)
        return "clarity";
    if (chain.surround().set_config(surround) != SurroundError::none)
        return "surround";
    if (chain.reverb().set_config(reverb) != ReverbError::none)
        return "reverb";
    if (chain.limiter().set_config(limiter) != LimiterError::none)
        return "limiter";
    for (std::size_t i = 0; i < effect_stage_count; ++i)
        static_cast<void>(chain.configure_enabled(static_cast<EffectStage>(i), enabled[i]));
    return nullptr;
}

ParamValue get_value(const ChainConfig& c, ParamId id)
{
    ParamValue v;
    switch (id) {
    case ParamId::eq_bands:               v.bands = c.equalizer.bands; break;
    case ParamId::eq_kaiser_beta:         v.number = c.equalizer.kaiser_beta; break;
    case ParamId::eq_tap_count:           v.number = c.equalizer.tap_count; break;
    case ParamId::clarity_intensity:      v.number = c.clarity.intensity; break;
    case ParamId::clarity_presence_boost: v.number = c.clarity.presence_boost_db; break;
    case ParamId::clarity_detail_boost:   v.number = c.clarity.detail_boost_db; break;
    case ParamId::clarity_sensitivity:    v.number = c.clarity.masking_sensitivity; break;
    case ParamId::clarity_attack:         v.number = c.clarity.attack_ms; break;
    case ParamId::clarity_release:        v.number = c.clarity.release_ms; break;
    case ParamId::surround_width:         v.number = c.surround.width; break;
    case ParamId::surround_depth:         v.number = c.surround.depth; break;
    case ParamId::reverb_room_size:       v.number = c.reverb.room_size; break;
    case ParamId::reverb_decay:           v.number = c.reverb.decay_time_seconds; break;
    case ParamId::reverb_damping:         v.number = c.reverb.damping_frequency_hz; break;
    case ParamId::reverb_pre_delay:       v.number = c.reverb.pre_delay_ms; break;
    case ParamId::reverb_wet:             v.number = c.reverb.wet; break;
    case ParamId::reverb_dry:             v.number = c.reverb.dry; break;
    case ParamId::reverb_width:           v.number = c.reverb.stereo_width; break;
    case ParamId::limiter_ceiling:        v.number = c.limiter.ceiling_db; break;
    case ParamId::limiter_lookahead:      v.number = c.limiter.lookahead_ms; break;
    case ParamId::limiter_release:        v.number = c.limiter.release_ms; break;
    case ParamId::eq_enabled:
    case ParamId::clarity_enabled:
    case ParamId::surround_enabled:
    case ParamId::reverb_enabled:
    case ParamId::limiter_enabled:
        v.number = c.enabled[static_cast<std::size_t>(*enabled_stage(id))] ? 1.0 : 0.0;
        break;
    case ParamId::limiter_output_gain:    v.number = c.limiter.output_gain_db; break;
    case ParamId::limiter_output_pan:     v.number = c.limiter.output_pan; break;
    case ParamId::surround_delay:         v.number = c.surround.delay_ms; break;
    case ParamId::surround_reverse:       v.number = c.surround.reverse ? 1.0 : 0.0; break;
    case ParamId::surround_mix:           v.number = c.surround.mix; break;
    case ParamId::surround_lp_cutoff:     v.number = c.surround.lp_cutoff_hz; break;
    case ParamId::count:                  break;
    }
    return v;
}

void set_value(ChainConfig& c, ParamId id, const ParamValue& v)
{
    const double x = v.number;
    switch (id) {
    case ParamId::eq_bands:               c.equalizer.bands = v.bands; break;
    case ParamId::eq_kaiser_beta:         c.equalizer.kaiser_beta = x; break;
    case ParamId::eq_tap_count:           c.equalizer.tap_count = static_cast<std::uint32_t>(x); break;
    case ParamId::clarity_intensity:      c.clarity.intensity = x; break;
    case ParamId::clarity_presence_boost: c.clarity.presence_boost_db = x; break;
    case ParamId::clarity_detail_boost:   c.clarity.detail_boost_db = x; break;
    case ParamId::clarity_sensitivity:    c.clarity.masking_sensitivity = x; break;
    case ParamId::clarity_attack:         c.clarity.attack_ms = x; break;
    case ParamId::clarity_release:        c.clarity.release_ms = x; break;
    case ParamId::surround_width:         c.surround.width = x; break;
    case ParamId::surround_depth:         c.surround.depth = x; break;
    case ParamId::reverb_room_size:       c.reverb.room_size = x; break;
    case ParamId::reverb_decay:           c.reverb.decay_time_seconds = x; break;
    case ParamId::reverb_damping:         c.reverb.damping_frequency_hz = x; break;
    case ParamId::reverb_pre_delay:       c.reverb.pre_delay_ms = x; break;
    case ParamId::reverb_wet:             c.reverb.wet = x; break;
    case ParamId::reverb_dry:             c.reverb.dry = x; break;
    case ParamId::reverb_width:           c.reverb.stereo_width = x; break;
    case ParamId::limiter_ceiling:        c.limiter.ceiling_db = x; break;
    case ParamId::limiter_lookahead:      c.limiter.lookahead_ms = x; break;
    case ParamId::limiter_release:        c.limiter.release_ms = x; break;
    case ParamId::eq_enabled:
    case ParamId::clarity_enabled:
    case ParamId::surround_enabled:
    case ParamId::reverb_enabled:
    case ParamId::limiter_enabled:
        c.enabled[static_cast<std::size_t>(*enabled_stage(id))] = x != 0.0;
        break;
    case ParamId::limiter_output_gain:    c.limiter.output_gain_db = x; break;
    case ParamId::limiter_output_pan:     c.limiter.output_pan = x; break;
    case ParamId::surround_delay:         c.surround.delay_ms = x; break;
    case ParamId::surround_reverse:       c.surround.reverse = x != 0.0; break;
    case ParamId::surround_mix:           c.surround.mix = x; break;
    case ParamId::surround_lp_cutoff:     c.surround.lp_cutoff_hz = x; break;
    case ParamId::count:                  break;
    }
}

ParamValue default_value(ParamId id)
{
    // The defaults of a default-constructed EffectChain (neutral preset).
    ChainConfig c;
    c.reverb.wet = 0.0;
    return get_value(c, id);
}

std::string check_value(ParamId id, const ParamValue& v)
{
    const ParamInfo& p = info(id);
    if (p.type == ParamType::bands) {
        if (v.bands.size() > FC::max_bands)
            return "at most " + std::to_string(FC::max_bands) + " bands";
        for (std::size_t i = 0; i < v.bands.size(); ++i) {
            const EqBand& b = v.bands[i];
            const std::string at = "band " + std::to_string(i) + ": ";
            if (!(std::isfinite(b.frequency_hz) && b.frequency_hz > 0.0))
                return at + "frequency_hz must be > 0";
            if (!finite_in(b.gain_db, FC::min_gain_db, FC::max_gain_db))
                return at + "gain_db must be in [" + num(FC::min_gain_db) + ", " + num(FC::max_gain_db) + "]";
            if (!finite_in(b.bandwidth_octaves, FC::min_bandwidth_octaves, FC::max_bandwidth_octaves))
                return at + "bandwidth_octaves must be in [" + num(FC::min_bandwidth_octaves) + ", "
                    + num(FC::max_bandwidth_octaves) + "]";
        }
        return {};
    }
    if (p.type == ParamType::boolean) {
        if (v.number != 0.0 && v.number != 1.0)
            return std::string(p.name) + " must be true or false";
        return {};
    }
    if (p.has_off_value && v.number == p.off_value)
        return {};   // the "off" value, outside the range by design
    if (!finite_in(v.number, p.min, p.max))
        return std::string(p.name) + " must be in [" + num(p.min) + ", " + num(p.max) + "]"
            + (p.has_off_value ? " or " + num(p.off_value) + " (off)" : std::string());
    // Only the structured constraints of the registry (also published to
    // clients by get_parameters): type, step, parity.
    if (p.type == ParamType::integer && v.number != std::floor(v.number))
        return std::string(p.name) + " must be an integer";
    if (p.step > 0.0) {
        const double k = (v.number - p.min) / p.step;
        if (std::fabs(k - std::round(k)) > 1e-9)
            return std::string(p.name) + " must be " + num(p.min) + " plus a multiple of " + num(p.step);
    }
    if (p.parity != ParamParity::none) {
        const bool odd = std::fmod(std::fabs(v.number), 2.0) == 1.0;
        if (p.parity == ParamParity::odd && !odd)
            return std::string(p.name) + " must be odd";
        if (p.parity == ParamParity::even && odd)
            return std::string(p.name) + " must be even";
    }
    return {};
}

std::string check_config(const ChainConfig& c, std::uint32_t sample_rate)
{
    if (const FirEqError e = sample_rate == 0 ? validate_config(c.equalizer)
                                              : validate_config(c.equalizer, sample_rate);
        e != FirEqError::none)
        return std::string("equalizer: ") + to_string(e);
    if (const ClarityError e = validate_config(c.clarity); e != ClarityError::none)
        return std::string("clarity: ") + to_string(e);
    if (const SurroundError e = validate_config(c.surround); e != SurroundError::none)
        return std::string("surround: ") + to_string(e);
    if (const ReverbError e = validate_config(c.reverb); e != ReverbError::none)
        return std::string("reverb: ") + to_string(e);
    if (const LimiterError e = validate_config(c.limiter); e != LimiterError::none)
        return std::string("limiter: ") + to_string(e);
    if (sample_rate != 0) {
        if (!(c.reverb.damping_frequency_hz < info(ParamId::reverb_damping).max_rate_fraction * sample_rate))
            return std::string("reverb: ") + to_string(ReverbError::damping_above_limit);
        if (c.surround.lp_cutoff_hz != SC::lp_off
            && !(c.surround.lp_cutoff_hz < info(ParamId::surround_lp_cutoff).max_rate_fraction * sample_rate))
            return std::string("surround: ") + to_string(SurroundError::lp_cutoff_above_limit);
        // Memory limit: a scratch reverb prepared with the candidate
        // configuration (control thread; allocates at most 4 MiB briefly).
        StereoReverb scratch(c.reverb);
        if (!scratch.prepare(sample_rate, 1))
            return std::string("reverb: ") + to_string(scratch.last_error());
    }
    return {};
}

} // namespace ciayn::control
