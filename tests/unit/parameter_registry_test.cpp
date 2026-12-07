// SPDX-License-Identifier: GPL-3.0-or-later
// Parameter registry (M15 §2.1, §7): stable ids, ranges equal to the DSP
// core's own validation limits, defaults equal to the neutral preset,
// classes per the support matrix, exact boundaries accepted, values outside
// (and NaN/Inf) rejected - never clamped - and get/set round trips.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/parameters.hpp>

#include "test_check.hpp"

#include <cmath>
#include <limits>
#include <set>
#include <string>

namespace {

using namespace ciayn::control;
using ciayn::test::check;

ParamValue num(double x)
{
    ParamValue v;
    v.number = x;
    return v;
}

void table()
{
    const auto& t = parameter_table();
    bool ids = true, names = true, lookup = true;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < t.size(); ++i) {
        ids = ids && static_cast<std::size_t>(t[i].id) == i;
        names = names && seen.insert(t[i].name).second;
        lookup = lookup && find_parameter(t[i].name) == t[i].id;
    }
    check(t.size() == 32 && ids && names && lookup, "32 parameters, unique ids/names, lookup round trip");
    check(!find_parameter("limiter.ceiling") && !find_parameter("") && !find_parameter("Limiter.ceiling_db"),
          "unknown / differently cased names are not found");

    using C = ParamClass;
    const std::pair<const char*, C> matrix[] = {
        {"limiter.ceiling_db", C::live_ramped},     {"limiter.release_ms", C::live},
        {"limiter.lookahead_ms", C::reconfigure},   {"surround.width", C::live_ramped},
        {"surround.depth", C::live_ramped},         {"clarity.intensity", C::live_ramped},
        {"clarity.presence_boost_db", C::live_ramped}, {"clarity.detail_boost_db", C::live_ramped},
        {"clarity.masking_sensitivity", C::live},   {"clarity.attack_ms", C::live},
        {"clarity.release_ms", C::live},            {"reverb.wet", C::live_ramped},
        {"reverb.dry", C::live_ramped},             {"reverb.stereo_width", C::live_ramped},
        {"reverb.decay_time_seconds", C::live_ramped}, {"reverb.damping_frequency_hz", C::live_ramped},
        {"reverb.room_size", C::reconfigure},       {"reverb.pre_delay_ms", C::reconfigure},
        {"equalizer.bands", C::live_ramped},        {"equalizer.kaiser_beta", C::live_ramped},
        {"equalizer.tap_count", C::reconfigure},
    };
    bool classes = true;
    for (const auto& [n, c] : matrix)
        classes = classes && info(*find_parameter(n)).cls == c;
    check(classes, "classes match the support matrix");
    check(info(ParamId::limiter_ceiling).ramp_ms == 50 && info(ParamId::surround_depth).ramp_ms == 50
              && info(ParamId::surround_width).ramp_ms == 20 && info(ParamId::reverb_decay).ramp_ms == 100
              && info(ParamId::eq_bands).ramp_ms == 20 && info(ParamId::limiter_release).ramp_ms == 0,
          "ramp times per the support matrix");
    check(credit_key(ParamId::eq_bands) == credit_key(ParamId::eq_kaiser_beta)
              && credit_key(ParamId::eq_bands) != credit_key(ParamId::eq_tap_count)
              && credit_name(credit_key(ParamId::eq_kaiser_beta)) == "equalizer.design"
              && std::string(info(ParamId::eq_kaiser_beta).group) == "equalizer.design",
          "equalizer.bands + kaiser_beta form one crediting group (equalizer.design)");
}

void ranges()
{
    using R = ciayn::dsp::ReverbConfig;
    using F = ciayn::dsp::FirEqualizerConfig;
    using L = ciayn::dsp::MasterLimiterConfig;
    check(info(ParamId::reverb_room_size).min == R::min_room_size && info(ParamId::reverb_room_size).max == R::max_room_size
              && info(ParamId::reverb_damping).max == R::max_damping_hz
              && info(ParamId::eq_tap_count).min == F::min_tap_count && info(ParamId::eq_tap_count).max == F::max_tap_count
              && info(ParamId::eq_kaiser_beta).max == F::max_kaiser_beta
              && info(ParamId::limiter_ceiling).min == L::min_ceiling_db && info(ParamId::limiter_ceiling).max == L::max_ceiling_db,
          "ranges are the DSP core's validation limits");

    bool bounds = true, outside = true, nonfinite = true;
    for (const ParamInfo& p : parameter_table()) {
        if (p.type == ParamType::bands)
            continue;
        double lo = p.min, hi = p.max;
        if (p.id == ParamId::eq_tap_count) {
            lo = F::min_tap_count;
            hi = F::max_tap_count;
        }
        bounds = bounds && check_value(p.id, num(lo)).empty() && check_value(p.id, num(hi)).empty();
        const double below = p.type == ParamType::integer ? lo - 2 : std::nextafter(lo, -1e300);
        const double above = p.type == ParamType::integer ? hi + 2 : std::nextafter(hi, 1e300);
        outside = outside && !check_value(p.id, num(below)).empty() && !check_value(p.id, num(above)).empty();
        nonfinite = nonfinite && !check_value(p.id, num(std::numeric_limits<double>::quiet_NaN())).empty()
            && !check_value(p.id, num(std::numeric_limits<double>::infinity())).empty()
            && !check_value(p.id, num(-std::numeric_limits<double>::infinity())).empty();
    }
    check(bounds, "every parameter: exact min and max accepted");
    check(outside, "every parameter: the next value outside the range is rejected (no clamping)");
    check(nonfinite, "every parameter: NaN, +Inf, -Inf rejected");
    check(!check_value(ParamId::eq_tap_count, num(1024)).empty() && !check_value(ParamId::eq_tap_count, num(1023.5)).empty()
              && check_value(ParamId::eq_tap_count, num(511)).empty(),
          "tap_count: even and fractional rejected, odd accepted");

    ParamValue b;
    b.bands.assign(F::max_bands, ciayn::dsp::EqBand{1000.0, 1.0, 1.0});
    const bool max_ok = check_value(ParamId::eq_bands, b).empty();
    b.bands.push_back({1000.0, 1.0, 1.0});
    check(max_ok && !check_value(ParamId::eq_bands, b).empty(), "bands: 32 accepted, 33 rejected");
    auto band_ok = [](double f, double g, double w) {
        ParamValue v;
        v.bands = {{f, g, w}};
        return check_value(ParamId::eq_bands, v).empty();
    };
    check(band_ok(20, 24, 6) && band_ok(1000, -24, 0.05) && !band_ok(0, 1, 1) && !band_ok(-5, 1, 1)
              && !band_ok(1000, 24.01, 1) && !band_ok(1000, 1, 0.04) && !band_ok(1000, 1, 6.5)
              && !band_ok(std::nan(""), 1, 1),
          "bands: per-band frequency/gain/bandwidth limits");
    ParamValue empty;
    check(check_value(ParamId::eq_bands, empty).empty(), "bands: empty list (flat) accepted");
}

void defaults_and_round_trip()
{
    ciayn::dsp::EffectChain chain;
    static_cast<void>(ciayn::backend::apply_preset(chain, ciayn::backend::Preset::neutral));
    const ChainConfig neutral = ChainConfig::from(chain);
    bool defaults = true;
    for (const ParamInfo& p : parameter_table())
        defaults = defaults && default_value(p.id) == get_value(neutral, p.id);
    check(defaults, "defaults equal the neutral preset");

    ChainConfig c = neutral;
    bool rt = true;
    for (const ParamInfo& p : parameter_table()) {
        ParamValue v = p.type == ParamType::bands     ? ParamValue{}
                     : p.type == ParamType::boolean ? num(0.0)   // the non-default value
                                                    : num(p.type == ParamType::integer ? 2047 : (p.min + p.max) / 2);
        if (p.type == ParamType::bands)
            v.bands = {{440.0, 3.0, 1.0}};
        set_value(c, p.id, v);
        rt = rt && get_value(c, p.id) == v;
    }
    check(rt, "get_value(set_value(x)) == x for every parameter");
    check(check_config(neutral, 48000).empty() && check_config(neutral, 0).empty(), "neutral passes check_config");
}

void rate_dependent()
{
    ChainConfig c;
    c.equalizer.bands = {{23000.0, 3.0, 0.5}};
    check(check_config(c, 0).empty() && !check_config(c, 44100).empty() && check_config(c, 96000).empty(),
          "band above Nyquist: rejected only at a rate where it is above Nyquist");
    ChainConfig d;
    d.reverb.damping_frequency_hz = 19900.0;
    check(check_config(d, 0).empty() && !check_config(d, 44100).empty() && check_config(d, 48000).empty(),
          "reverb damping >= 0.45 fs rejected at that rate");
    ChainConfig e;
    e.equalizer.bands = {{1000.0, 24.0, 1.0}, {1000.0, 24.0, 1.0}};
    check(!check_config(e, 48000).empty(), "combined EQ gain beyond the limit rejected");
    const std::string why = check_config(d, 44100);
    check(why.rfind("reverb:", 0) == 0, "check_config names the effect");
}

} // namespace

int main()
{
    table();
    ranges();
    defaults_and_round_trip();
    rate_dependent();
    return ciayn::test::finish("parameter registry");
}
