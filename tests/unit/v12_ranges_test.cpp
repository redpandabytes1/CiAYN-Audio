// SPDX-License-Identifier: GPL-3.0-or-later
// CiAYN 1.2 ranges: reverb.dry 0 - 2 (linear gain, 2.0 = +6.02 dB of the
// unprocessed signal; wet stays 0 - 1) and surround.width 0 - 5 (side gain).
// Defaults unchanged (dry 1, width 1). Checked at every layer:
//   * DSP validation: the new maxima accepted, the next double above them
//     and NaN/inf rejected, wet independent of dry;
//   * registry and protocol metadata (min/max/default), set_parameters
//     accepting the maxima and rejecting anything beyond (out_of_range,
//     never clamped, the previous value kept);
//   * signal: dry 2.0 is exactly 2 x the input, wet and dry add
//     independently, width 5 is exactly mid +/- 5 x side, live ramps reach
//     the same output as a static configuration, outputs stay finite at
//     +/-FLT_MAX;
//   * limiter protection: the hottest 1.2 chain never exceeds the ceiling.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/control/protocol.hpp>
#include <ciayn/dsp/differential_surround.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/stereo_reverb.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace dsp = ciayn::dsp;
namespace control = ciayn::control;
namespace json = ciayn::control::json;
using ciayn::test::check;
using control::ParamId;
using control::ParamValue;
using dsp::DifferentialSurround;
using dsp::DifferentialSurroundConfig;
using dsp::ReverbConfig;
using dsp::ReverbError;
using dsp::StereoReverb;
using dsp::SurroundError;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kBlock = 512;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr float kFltMax = std::numeric_limits<float>::max();

double above(double x) { return std::nextafter(x, kInf); }

using Signal = std::vector<float>;

Signal noise(std::size_t n, std::uint32_t seed, float amplitude)
{
    Signal s(n);
    std::uint32_t state = seed;
    for (float& v : s) {
        state = state * 1664525U + 1013904223U;
        const auto unit = static_cast<float>(state >> 8) / 16777215.0F;
        v = amplitude * (2.0F * unit - 1.0F);
    }
    return s;
}

template <typename P>
void run(P& p, Signal& l, Signal& r)
{
    for (std::size_t off = 0; off < l.size(); off += kBlock) {
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(kBlock, l.size() - off));
        p.process(dsp::AudioBlock{l.data() + off, r.data() + off, n, kRate});
    }
}

bool finite(const Signal& s)
{
    return std::all_of(s.begin(), s.end(), [](float v) { return std::isfinite(v); });
}

double peak(const Signal& l, const Signal& r)
{
    double p = 0.0;
    for (std::size_t i = 0; i < l.size(); ++i)
        p = std::max({p, std::fabs(static_cast<double>(l[i])), std::fabs(static_cast<double>(r[i]))});
    return p;
}

ParamValue num(double x)
{
    ParamValue v;
    v.number = x;
    return v;
}

// ------------------------------------------------------------------ DSP

void test_dsp_limits()
{
    const ReverbConfig rd;
    const DifferentialSurroundConfig sd;
    check(rd.dry == 1.0 && rd.wet == 0.25 && sd.width == 1.0, "defaults unchanged: reverb dry 1.0, wet 0.25, surround width 1.0");
    check(ReverbConfig::max_dry == 2.0 && ReverbConfig::min_dry == 0.0 && ReverbConfig::max_level == 1.0
              && DifferentialSurroundConfig::max_width == 5.0 && DifferentialSurroundConfig::min_width == 0.0,
          "limits: dry 0 - 2, wet 0 - 1, width 0 - 5");

    auto reverb_with = [](double wet, double dry) {
        ReverbConfig c;
        c.wet = wet;
        c.dry = dry;
        return dsp::validate_config(c);
    };
    check(reverb_with(0.25, 2.0) == ReverbError::none && reverb_with(1.0, 2.0) == ReverbError::none
              && reverb_with(0.0, 0.0) == ReverbError::none && reverb_with(0.25, 1.5) == ReverbError::none,
          "reverb: dry 2.0 (also with wet 1.0), 1.5 and 0 accepted");
    bool dry_rejected = true;
    for (const double v : {above(2.0), 2.01, 3.0, -0.01, kNaN, kInf, -kInf})
        dry_rejected = dry_rejected && reverb_with(0.25, v) == ReverbError::dry_invalid;
    check(dry_rejected, "reverb: dry above 2.0 (next double, 2.01, 3), below 0, NaN, +/-inf: dry_invalid");
    check(reverb_with(above(1.0), 1.0) == ReverbError::wet_invalid && reverb_with(2.0, 1.0) == ReverbError::wet_invalid,
          "reverb: wet keeps its own range (above 1.0 still wet_invalid)");

    auto width_err = [](double w) {
        DifferentialSurroundConfig c;
        c.width = w;
        return dsp::validate_config(c);
    };
    check(width_err(5.0) == SurroundError::none && width_err(2.5) == SurroundError::none && width_err(2.0) == SurroundError::none
              && width_err(0.0) == SurroundError::none,
          "surround: width 5.0, 2.5, 2.0 and 0 accepted");
    bool width_rejected = true;
    for (const double v : {above(5.0), 5.01, 9.0, -0.01, kNaN, kInf})
        width_rejected = width_rejected && width_err(v) == SurroundError::width_invalid;
    check(width_rejected, "surround: width above 5.0 (next double, 5.01, 9), below 0, NaN, inf: width_invalid");

    DifferentialSurroundConfig w5;
    w5.width = 5.0;
    w5.depth = 1.0;
    DifferentialSurround ok(w5);
    DifferentialSurroundConfig w6;
    w6.width = above(5.0);
    DifferentialSurround bad(w6);
    check(ok.prepare(kRate, kBlock) && !bad.prepare(kRate, kBlock) && bad.last_error() == SurroundError::width_invalid,
          "surround: width 5 prepares, the next double above fails preparation");
    ReverbConfig d2;
    d2.dry = 2.0;
    StereoReverb rok(d2);
    ReverbConfig d3;
    d3.dry = above(2.0);
    StereoReverb rbad(d3);
    check(rok.prepare(kRate, kBlock) && !rbad.prepare(kRate, kBlock) && rbad.last_error() == ReverbError::dry_invalid,
          "reverb: dry 2 prepares, the next double above fails preparation");
}

// ------------------------------------------------------------------ registry

void test_registry()
{
    const control::ParamInfo& dry = control::info(ParamId::reverb_dry);
    const control::ParamInfo& wet = control::info(ParamId::reverb_wet);
    const control::ParamInfo& width = control::info(ParamId::surround_width);
    check(dry.min == 0.0 && dry.max == 2.0 && control::default_value(ParamId::reverb_dry).number == 1.0,
          "registry: reverb.dry min 0, max 2, default 1");
    check(wet.min == 0.0 && wet.max == 1.0, "registry: reverb.wet unchanged (0 - 1)");
    check(width.min == 0.0 && width.max == 5.0 && control::default_value(ParamId::surround_width).number == 1.0,
          "registry: surround.width min 0, max 5, default 1");
    check(dry.cls == control::ParamClass::live_ramped && width.cls == control::ParamClass::live_ramped
              && dry.ramp_ms == 20.0 && width.ramp_ms == 20.0,
          "registry: both stay live_ramped (20 ms)");

    check(control::check_value(ParamId::reverb_dry, num(2.0)).empty()
              && control::check_value(ParamId::surround_width, num(5.0)).empty(),
          "check_value: dry 2.0 and width 5.0 accepted (exact boundaries)");
    check(!control::check_value(ParamId::reverb_dry, num(above(2.0))).empty()
              && !control::check_value(ParamId::reverb_dry, num(2.01)).empty()
              && !control::check_value(ParamId::surround_width, num(above(5.0))).empty()
              && !control::check_value(ParamId::surround_width, num(5.01)).empty()
              && !control::check_value(ParamId::reverb_wet, num(1.5)).empty(),
          "check_value: beyond the maxima rejected (and wet 1.5)");

    control::ChainConfig c = control::ChainConfig{};
    control::set_value(c, ParamId::reverb_dry, num(2.0));
    control::set_value(c, ParamId::surround_width, num(5.0));
    check(control::check_config(c, kRate).empty() && c.reverb.dry == 2.0 && c.surround.width == 5.0,
          "check_config: a configuration at both maxima is valid");
}

// ------------------------------------------------------------------ protocol

struct Rig {
    ciayn::backend::StereoBridge bridge;
    control::LiveController ctl;
    control::Protocol proto;
    std::vector<float> in = std::vector<float>(256, 0.1F);
    std::vector<float> out_l = std::vector<float>(256);
    std::vector<float> out_r = std::vector<float>(256);
    Rig() : ctl(bridge, (static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), ciayn::backend::Preset::neutral)),
                         ciayn::backend::Preset::neutral)),
            proto(ctl)
    {
        proto.set_completer([](control::ClientId, const std::string&) {});
        settle(4);
    }
    void block()
    {
        static_cast<void>(bridge.process(ciayn::backend::PortBuffer{in.data(), 256}, ciayn::backend::PortBuffer{in.data(), 256},
                                         ciayn::backend::PortBuffer{out_l.data(), 256},
                                         ciayn::backend::PortBuffer{out_r.data(), 256}, 256, 1, kRate));
    }
    void settle(int n)
    {
        for (int i = 0; i < n; ++i) {
            block();
            ctl.tick();
            proto.tick(control::Clock::now());
        }
    }
    json::Value call(const std::string& line)
    {
        const std::optional<std::string> r = proto.handle_request(1, line);
        json::Value v;
        json::ParseError e;
        if (!r || !json::parse(*r, v, e))
            return json::Value();
        return v;
    }
    std::string set(const char* param, double value)
    {
        char line[256];
        std::snprintf(line, sizeof line, R"({"v":1,"cmd":"set_parameters","changes":[{"param":"%s","value":%.17g}]})",
                      param, value);
        const json::Value r = call(line);
        const json::Value* e = r.find("error");
        const json::Value* c = e != nullptr ? e->find("code") : nullptr;
        return c != nullptr && c->is_string() ? c->as_string() : "";
    }
    const json::Value* meta(const char* id)
    {
        params_ = call(R"({"v":1,"cmd":"get_parameters"})");
        const json::Value* res = params_.find("result");
        const json::Value* list = res != nullptr ? res->find("parameters") : nullptr;
        if (list == nullptr)
            return nullptr;
        for (const json::Value& p : list->items())
            if (p.find("id")->as_string() == id)
                return &p;
        return nullptr;
    }
    double value(const char* id)
    {
        const json::Value* m = meta(id);
        return m != nullptr ? m->find("value")->as_number() : kNaN;
    }
    json::Value params_;
};

void test_protocol()
{
    Rig r;
    const json::Value* dry = r.meta("reverb.dry");
    check(dry != nullptr && dry->find("min")->as_number() == 0.0 && dry->find("max")->as_number() == 2.0
              && dry->find("default")->as_number() == 1.0,
          "get_parameters: reverb.dry min 0, max 2, default 1");
    const json::Value* width = r.meta("surround.width");
    check(width != nullptr && width->find("min")->as_number() == 0.0 && width->find("max")->as_number() == 5.0
              && width->find("default")->as_number() == 1.0,
          "get_parameters: surround.width min 0, max 5, default 1");
    const json::Value* wet = r.meta("reverb.wet");
    check(wet != nullptr && wet->find("max")->as_number() == 1.0, "get_parameters: reverb.wet max still 1");

    const double before = r.out_l[255];
    check(r.set("reverb.dry", 2.0).empty() && r.set("surround.width", 5.0).empty(), "set_parameters: dry 2.0 and width 5.0 accepted");
    r.settle(16);
    check(r.value("reverb.dry") == 2.0 && r.value("surround.width") == 5.0, "the engine reports dry 2.0 and width 5.0");
    check(std::fabs(r.out_l[255] - 2.0 * before) <= 1e-6 && std::fabs(r.out_r[255] - 2.0 * before) <= 1e-6,
          "through the whole chain: dry 2.0 doubles the output (L = R, so width 5 has no side to scale)");

    check(r.set("reverb.dry", above(2.0)) == "out_of_range" && r.set("reverb.dry", 2.01) == "out_of_range"
              && r.set("surround.width", above(5.0)) == "out_of_range" && r.set("surround.width", 5.01) == "out_of_range",
          "set_parameters: beyond the maxima -> out_of_range");
    r.settle(4);
    check(r.value("reverb.dry") == 2.0 && r.value("surround.width") == 5.0,
          "a rejected value is never clamped: the previous values are kept");
}

// ------------------------------------------------------------------ signal

void test_reverb_signal()
{
    const Signal ref_l = noise(20000, 11, 0.4F);
    const Signal ref_r = noise(20000, 12, 0.4F);

    ReverbConfig c;
    c.wet = 0.0;
    c.dry = 2.0;
    StereoReverb rv(c);
    static_cast<void>(rv.prepare(kRate, kBlock));
    Signal l = ref_l, r = ref_r;
    run(rv, l, r);
    bool exact = !rv.is_bypassed();
    for (std::size_t i = 0; i < l.size(); ++i)
        exact = exact && l[i] == 2.0F * ref_l[i] && r[i] == 2.0F * ref_r[i];
    check(exact, "reverb wet 0, dry 2.0: output is exactly 2 x the input (linear gain 2.0)");

    // Wet and dry stay independent: (wet 0.5, dry 2) == 2 x + (wet 0.5, dry 0).
    ReverbConfig mix;
    mix.wet = 0.5;
    mix.dry = 2.0;
    ReverbConfig wet_only = mix;
    wet_only.dry = 0.0;
    StereoReverb a(mix), b(wet_only);
    static_cast<void>(a.prepare(kRate, kBlock));
    static_cast<void>(b.prepare(kRate, kBlock));
    Signal al = ref_l, ar = ref_r, bl = ref_l, br = ref_r;
    run(a, al, ar);
    run(b, bl, br);
    double err = 0.0;
    for (std::size_t i = 0; i < al.size(); ++i) {
        err = std::max(err, std::fabs(al[i] - (2.0 * ref_l[i] + bl[i])));
        err = std::max(err, std::fabs(ar[i] - (2.0 * ref_r[i] + br[i])));
    }
    check(err <= 1e-6, "reverb wet 0.5, dry 2.0 == 2 x input + the wet-only output (independent wet and dry)");

    // Live: dry 1 -> 2 ramps (20 ms) and then equals the static result.
    ReverbConfig bypass;
    bypass.wet = 0.0;
    bypass.dry = 1.0;
    StereoReverb live(bypass);
    static_cast<void>(live.prepare(kRate, kBlock));
    Signal ll = ref_l, lr = ref_r;
    for (std::size_t off = 0; off < ll.size(); off += kBlock) {
        if (off == 4 * kBlock) {
            dsp::LiveUpdate u;
            u.target = dsp::LiveTarget::reverb_mix;
            u.v[0] = 0.0;
            u.v[1] = 2.0;
            u.v[2] = 1.0;
            live.apply_live(u);
        }
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(kBlock, ll.size() - off));
        live.process(dsp::AudioBlock{ll.data() + off, lr.data() + off, n, kRate});
    }
    bool bounded = true, settled = true;
    const std::size_t ramp_end = 4 * kBlock + 960;
    for (std::size_t i = 0; i < ll.size(); ++i) {
        bounded = bounded && std::fabs(ll[i]) <= 2.0 * std::fabs(ref_l[i]) + 1e-7
                  && std::fabs(ll[i]) >= std::fabs(ref_l[i]) - 1e-7;
        if (i >= ramp_end)
            settled = settled && ll[i] == 2.0F * ref_l[i] && lr[i] == 2.0F * ref_r[i];
    }
    check(bounded, "live dry 1 -> 2: the gain moves monotonically between 1 and 2 (no overshoot)");
    check(settled, "live dry 1 -> 2: after the 20 ms ramp the output is exactly 2 x");

    // Finite at the float limit (dry 2 x FLT_MAX saturates instead of inf).
    Signal xl(2048), xr(2048);
    for (std::size_t i = 0; i < xl.size(); ++i) {
        xl[i] = (i % 2 == 0) ? kFltMax : -kFltMax;
        xr[i] = -xl[i];
    }
    StereoReverb hot(c);
    static_cast<void>(hot.prepare(kRate, kBlock));
    Signal hl = xl, hr = xr;
    run(hot, hl, hr);
    StereoReverb hot_mix(mix);
    static_cast<void>(hot_mix.prepare(kRate, kBlock));
    Signal ml = xl, mr = xr;
    run(hot_mix, ml, mr);
    check(finite(hl) && finite(hr) && finite(ml) && finite(mr) && hl[0] == kFltMax && hl[1] == -kFltMax,
          "dry 2.0 at +/-FLT_MAX: output saturates to the float range (finite), dry-only and mixed paths");
}

void test_surround_signal()
{
    const Signal ref_l = noise(20000, 21, 0.3F);
    const Signal ref_r = noise(20000, 22, 0.3F);
    auto expected = [&](std::size_t i, double w, bool left) {
        const double l = ref_l[i], r = ref_r[i];
        const double mid = 0.5 * (l + r);
        const double side = 0.5 * (l - r) * w;
        return static_cast<float>(left ? mid + side : mid - side);
    };

    DifferentialSurroundConfig c;
    c.width = 5.0;
    DifferentialSurround s(c);
    static_cast<void>(s.prepare(kRate, kBlock));
    Signal l = ref_l, r = ref_r;
    run(s, l, r);
    bool exact = !s.is_bypassed();
    for (std::size_t i = 0; i < l.size(); ++i)
        exact = exact && l[i] == expected(i, 5.0, true) && r[i] == expected(i, 5.0, false);
    check(exact, "surround width 5.0, depth 0: L' = M + 5 S, R' = M - 5 S exactly (mid unchanged)");

    // Live: width 1 -> 5 ramps over 20 ms, then equals the static result.
    DifferentialSurround live;
    static_cast<void>(live.prepare(kRate, kBlock));
    Signal ll = ref_l, lr = ref_r;
    for (std::size_t off = 0; off < ll.size(); off += kBlock) {
        if (off == 4 * kBlock) {
            dsp::LiveUpdate u;
            u.target = dsp::LiveTarget::surround_width;
            u.v[0] = 5.0;
            live.apply_live(u);
        }
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(kBlock, ll.size() - off));
        live.process(dsp::AudioBlock{ll.data() + off, lr.data() + off, n, kRate});
    }
    bool before = true, settled = true;
    for (std::size_t i = 0; i < ll.size(); ++i) {
        if (i < 4 * kBlock)
            before = before && ll[i] == ref_l[i] && lr[i] == ref_r[i];
        if (i >= 4 * kBlock + 960 + kBlock)
            settled = settled && std::fabs(ll[i] - expected(i, 5.0, true)) <= 1e-6
                      && std::fabs(lr[i] - expected(i, 5.0, false)) <= 1e-6;
    }
    check(before && settled, "live width 1 -> 5: unchanged before, the static width-5 output after the 20 ms ramp");

    // Finite at the float limit (5 x side of +/-FLT_MAX saturates).
    Signal xl(2048), xr(2048);
    for (std::size_t i = 0; i < xl.size(); ++i) {
        xl[i] = (i % 2 == 0) ? kFltMax : -kFltMax;
        xr[i] = -xl[i];
    }
    DifferentialSurround hot(c);
    static_cast<void>(hot.prepare(kRate, kBlock));
    run(hot, xl, xr);
    check(finite(xl) && finite(xr), "width 5.0 at +/-FLT_MAX (pure side): finite output");
}

// ------------------------------------------------------------------ limiter

void configure_hot(dsp::EffectChain& chain, double ceiling_db)
{
    dsp::FirEqualizerConfig eq;
    eq.bands = {{2000.0, 12.0, 2.0}, {80.0, 10.0, 1.5}};
    dsp::ClarityConfig clarity;
    clarity.intensity = 1.0;
    clarity.presence_boost_db = 6.0;
    clarity.detail_boost_db = 4.0;
    clarity.masking_sensitivity = 1.0;
    DifferentialSurroundConfig surround;
    surround.width = 5.0;
    surround.depth = 1.0;
    ReverbConfig reverb;
    reverb.wet = 1.0;
    reverb.dry = 2.0;
    reverb.stereo_width = 2.0;
    dsp::MasterLimiterConfig lim;
    lim.ceiling_db = ceiling_db;
    static_cast<void>(chain.equalizer().set_config(eq));
    static_cast<void>(chain.clarity().set_config(clarity));
    static_cast<void>(chain.surround().set_config(surround));
    static_cast<void>(chain.reverb().set_config(reverb));
    static_cast<void>(chain.limiter().set_config(lim));
    static_cast<void>(chain.prepare(kRate, kBlock));
}

void test_limiter_protection()
{
    for (const double ceiling_db : {-0.3, -6.0}) {
        dsp::EffectChain chain;
        configure_hot(chain, ceiling_db);
        // 5 s: wide noise (L != R, so width 5 matters) plus sines, peak 0.9.
        const std::size_t n = 5U * kRate;
        Signal l = noise(n, 31, 0.6F), r = noise(n, 32, 0.6F);
        for (std::size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kRate;
            l[i] += static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 220 * t));
            r[i] -= static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 330 * t));
        }
        const double in_peak = peak(l, r);
        run(chain, l, r);
        const double c = chain.limiter().ceiling_linear();
        const double out_peak = peak(l, r);
        std::printf("[INFO] 1.2 hot chain (width 5, dry 2, wet 1, EQ +12 dB, clarity max), ceiling %.1f dB: "
                    "input peak %.3f, output peak %.6f, ceiling %.6f\n",
                    ceiling_db, in_peak, out_peak, c);
        check(out_peak <= c * (1.0 + 1e-6) && finite(l) && finite(r),
              ceiling_db > -1.0 ? "limiter: the hottest 1.2 chain never exceeds a -0.3 dB ceiling (5 s)"
                                : "limiter: the hottest 1.2 chain never exceeds a -6 dB ceiling (5 s)");
    }

    dsp::EffectChain chain;
    configure_hot(chain, -0.3);
    Signal l(9600), r(9600);
    for (std::size_t i = 0; i < l.size(); ++i) {
        l[i] = (i % 2 == 0) ? kFltMax : -kFltMax;
        r[i] = (i % 3 == 0) ? kFltMax : -kFltMax;
    }
    run(chain, l, r);
    check(finite(l) && finite(r) && peak(l, r) <= chain.limiter().ceiling_linear() * (1.0 + 1e-6),
          "limiter: +/-FLT_MAX through the hottest 1.2 chain: finite and within the ceiling");
}

} // namespace

int main()
{
    test_dsp_limits();
    test_registry();
    test_protocol();
    test_reverb_signal();
    test_surround_signal();
    test_limiter_protection();
    return ciayn::test::finish("CiAYN 1.2 ranges");
}
