// SPDX-License-Identifier: GPL-3.0-or-later
// v1.1 limiter output and surround extensions:
//   Limiter: balance law; defaults keep the v1 path; |out| <= ceiling on
//   every sample at +12 dB, every pan, and under simultaneous random gain /
//   pan / ceiling changes; linear 20 ms gain ramp; limiter off = the
//   compensated dry signal whatever its gain and pan.
//   Surround: L + R invariance under random settings and live changes;
//   reverse = exact channel swap; side delay = exactly D samples; mix 0 =
//   exact dry; LP -3 dB at fc, 12 dB/octave, stable under fast sweeps;
//   click-free live changes; defaults keep the v1 path; rate limit; no
//   allocation or lock on the audio path.

#include <ciayn/control/parameters.hpp>
#include <ciayn/dsp/differential_surround.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/master_limiter.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include "rt_guard.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace ciayn::dsp;
void check(bool ok, const std::string& name)
{
    ciayn::test::check(ok, name.c_str());
}

constexpr std::uint32_t fs = 48000;
constexpr std::uint32_t block = 256;

struct Stereo {
    std::vector<float> l;
    std::vector<float> r;
};

Stereo noise(std::size_t n, float amp, unsigned seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> d(-amp, amp);
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        s.l[i] = d(rng);
        s.r[i] = d(rng);
    }
    return s;
}

Stereo tones(std::size_t n, double amp = 0.3)
{
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / fs;
        s.l[i] = static_cast<float>(amp * std::sin(2 * std::numbers::pi * 440.0 * t)
                                    + 0.5 * amp * std::sin(2 * std::numbers::pi * 3100.0 * t));
        s.r[i] = static_cast<float>(amp * std::sin(2 * std::numbers::pi * 660.0 * t + 0.4)
                                    + 0.5 * amp * std::sin(2 * std::numbers::pi * 5300.0 * t));
    }
    return s;
}

// Processes `in` in blocks of `n` frames; `between(k)` runs before block k
// (audio thread, under the RT scope).
template <class P, class F>
Stereo run(P& p, const Stereo& in, std::uint32_t n, F&& between)
{
    Stereo out = in;
    std::size_t k = 0;
    for (std::size_t pos = 0; pos < in.l.size(); pos += n, ++k) {
        const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(n, in.l.size() - pos));
        const RtScope rt;
        between(k);
        p.process(AudioBlock{out.l.data() + pos, out.r.data() + pos, count, fs});
    }
    return out;
}

template <class P>
Stereo run(P& p, const Stereo& in, std::uint32_t n = block)
{
    return run(p, in, n, [](std::size_t) {});
}

bool same(const Stereo& a, const Stereo& b)
{
    return a.l == b.l && a.r == b.r;
}

LiveUpdate limiter_output(double gain_db, double pan)
{
    LiveUpdate u;
    u.target = LiveTarget::limiter_output;
    MasterLimiter::output_factors_for(gain_db, pan, u.v[0], u.v[1]);
    return u;
}

LiveUpdate limiter_ceiling(double db)
{
    LiveUpdate u;
    u.target = LiveTarget::limiter_ceiling;
    u.v[0] = MasterLimiter::ceiling_linear_for(db);
    return u;
}

LiveUpdate surround_extra(double delay_ms, bool reverse, double mix, double lp_hz)
{
    LiveUpdate u;
    u.target = LiveTarget::surround_extra;
    u.v[0] = delay_ms;
    u.v[1] = reverse ? 1.0 : 0.0;
    u.v[2] = mix;
    u.v[3] = lp_hz;
    return u;
}

double max_delta(const Stereo& s, std::size_t from, std::size_t to)
{
    double d = 0.0;
    for (std::size_t i = std::max<std::size_t>(from, 1); i < to; ++i)
        d = std::max({d, std::fabs(double(s.l[i]) - s.l[i - 1]), std::fabs(double(s.r[i]) - s.r[i - 1])});
    return d;
}

// ---------------------------------------------------------------- limiter

void limiter_balance_law()
{
    double l = 0, r = 0;
    bool ok = true;
    MasterLimiter::output_factors_for(0.0, 0.0, l, r);
    ok = ok && l == 1.0 && r == 1.0;
    MasterLimiter::output_factors_for(0.0, -0.5, l, r);
    ok = ok && l == 1.0 && r == 0.5;
    MasterLimiter::output_factors_for(0.0, 0.25, l, r);
    ok = ok && l == 0.75 && r == 1.0;
    MasterLimiter::output_factors_for(0.0, -1.0, l, r);
    ok = ok && l == 1.0 && r == 0.0;
    MasterLimiter::output_factors_for(0.0, 1.0, l, r);
    ok = ok && l == 0.0 && r == 1.0;
    MasterLimiter::output_factors_for(6.0, 0.5, l, r);
    const double g = std::pow(10.0, 6.0 / 20.0);
    ok = ok && std::fabs(l - 0.5 * g) < 1e-15 && std::fabs(r - g) < 1e-15;
    check(ok, "limiter balance law: centre unity, opposite side attenuated (1 - |p|), gain 10^(dB/20)");

    MasterLimiterConfig bad;
    bad.output_gain_db = 12.5;
    MasterLimiterConfig bad2;
    bad2.output_pan = -1.01;
    check(validate_config(bad) == LimiterError::output_gain_invalid
              && validate_config(bad2) == LimiterError::output_pan_invalid,
          "limiter output gain / pan outside [-12, 12] dB / [-1, 1]: refused");
}

void limiter_defaults_v1_path()
{
    const Stereo in = noise(fs, 1.5F, 1);
    MasterLimiter a;
    MasterLimiter b;
    static_cast<void>(a.prepare(fs, block));
    static_cast<void>(b.prepare(fs, block));
    const Stereo oa = run(a, in);
    // A live update to the default output (0 dB, centre) does not ramp or
    // leave the v1 path.
    const Stereo ob = run(b, in, block, [&](std::size_t k) {
        if (k == 3)
            b.apply_live(limiter_output(0.0, 0.0));
    });
    check(!a.output_scaled() && !b.output_scaled() && same(oa, ob),
          "limiter at 0 dB / centre: the v1 path, bit-identical (also after a no-op live update)");
}

void limiter_ceiling_guarantee()
{
    // Static: +12 dB at every pan, full-scale noise.
    bool ok = true;
    double worst = 0.0;
    for (const double pan : {-1.0, -0.6, 0.0, 0.3, 1.0}) {
        MasterLimiterConfig c;
        c.output_gain_db = 12.0;
        c.output_pan = pan;
        c.ceiling_db = -1.0;
        MasterLimiter m(c);
        static_cast<void>(m.prepare(fs, block));
        const Stereo out = run(m, noise(fs, 1.0F, 2), block);
        const double lim = MasterLimiter::ceiling_linear_for(-1.0) * (1 + 1e-6);
        for (std::size_t i = 0; i < out.l.size(); ++i) {
            worst = std::max({worst, std::fabs(double(out.l[i])), std::fabs(double(out.r[i]))});
            ok = ok && std::fabs(out.l[i]) <= lim && std::fabs(out.r[i]) <= lim;
        }
    }
    check(ok, "limiter at +12 dB, pans -1..1, full-scale noise: |out| <= ceiling on every sample (peak "
                  + std::to_string(worst) + ")");

    // Simultaneous random changes of gain, pan and ceiling, one-frame blocks
    // so the instantaneous ceiling is observable after every frame.
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> gain(-12, 12), pan(-1, 1), ceil(-12, 0);
    std::uniform_int_distribution<int> every(1, 400);
    MasterLimiter m;
    static_cast<void>(m.prepare(fs, block));
    const Stereo in = noise(fs * 3, 1.0F, 3);
    Stereo out = in;
    bool held = true;
    int changes = 0;
    int next = every(rng);
    double ratio = 0.0;
    for (std::size_t i = 0; i < in.l.size(); ++i) {
        const RtScope rt;
        if (--next == 0) {
            next = every(rng);
            m.apply_live(limiter_output(gain(rng), pan(rng)));
            m.apply_live(limiter_ceiling(ceil(rng)));
            ++changes;
        }
        m.process(AudioBlock{out.l.data() + i, out.r.data() + i, 1, fs});
        const double c = m.ceiling_linear();
        const double peak = std::max(std::fabs(double(out.l[i])), std::fabs(double(out.r[i])));
        ratio = std::max(ratio, peak / c);
        held = held && peak <= c * (1 + 1e-6);
    }
    check(held && changes > 300, "limiter: " + std::to_string(changes)
                                     + " simultaneous random gain/pan/ceiling changes: |out| <= instantaneous "
                                       "ceiling on every sample (max ratio "
                                     + std::to_string(ratio) + ")");
}

void limiter_gain_ramp()
{
    // DC 0.1 below the ceiling, no lookahead: out = 0.1 * factor(n), a
    // linear 20 ms ramp from 1 to 10^(6/20).
    MasterLimiterConfig c;
    c.lookahead_ms = 0.0;
    c.ceiling_db = 0.0;
    MasterLimiter m(c);
    static_cast<void>(m.prepare(fs, block));
    Stereo in{std::vector<float>(fs / 10, 0.1F), std::vector<float>(fs / 10, 0.1F)};
    const Stereo out = run(m, in, block, [&](std::size_t k) {
        if (k == 1)
            m.apply_live(limiter_output(6.0, 0.0));
    });
    const double target = 0.1 * std::pow(10.0, 6.0 / 20.0);
    const double step = (target - 0.1) / ramp_frames(limiter_output_ramp_ms, fs);
    bool monotone = true;
    double worst = 0.0;
    for (std::size_t i = 1; i < out.l.size(); ++i) {
        const double d = double(out.l[i]) - out.l[i - 1];
        monotone = monotone && d >= -1e-7;
        worst = std::max(worst, d);
    }
    check(monotone && worst <= step * 1.01 + 1e-7 && std::fabs(out.l.back() - target) < 1e-6
              && out.l[block - 1] == 0.1F,
          "limiter gain change: linear 20 ms ramp, no step (max step " + std::to_string(worst) + ")");
}

void limiter_off_ignores_output()
{
    // Every stage off: the chain is a pure delay of its latency, whatever
    // the limiter's gain and pan.
    const Stereo in = noise(fs / 2, 0.9F, 4);
    Stereo outs[2];
    std::uint32_t latency = 0;
    for (int k = 0; k < 2; ++k) {
        EffectChain c;
        MasterLimiterConfig lc;
        lc.output_gain_db = k == 0 ? 0.0 : 12.0;
        lc.output_pan = k == 0 ? 0.0 : 0.7;
        static_cast<void>(c.limiter().set_config(lc));
        for (std::size_t s = 0; s < effect_stage_count; ++s)
            static_cast<void>(c.set_enabled(static_cast<EffectStage>(s), false));
        static_cast<void>(c.prepare(fs, block));
        latency = c.latency_samples();
        outs[k] = run(c, in);
    }
    bool delayed = true;
    for (std::size_t i = latency; i < in.l.size(); ++i)
        delayed = delayed && outs[1].l[i] == in.l[i - latency] && outs[1].r[i] == in.r[i - latency];
    check(same(outs[0], outs[1]) && delayed,
          "limiter off: output = input delayed by the chain latency, bit-exact, at +12 dB / pan 0.7 too");
}

// ---------------------------------------------------------------- surround

std::unique_ptr<DifferentialSurround> make_surround(DifferentialSurroundConfig c)
{
    auto s = std::make_unique<DifferentialSurround>(c);
    static_cast<void>(s->prepare(fs, block));
    return s;
}

void surround_validation()
{
    using SC = DifferentialSurroundConfig;
    auto err = [](auto f) {
        SC c;
        f(c);
        return validate_config(c);
    };
    check(err([](SC& c) { c.delay_ms = 20.5; }) == SurroundError::delay_invalid
              && err([](SC& c) { c.mix = 1.1; }) == SurroundError::mix_invalid
              && err([](SC& c) { c.lp_cutoff_hz = 150; }) == SurroundError::lp_cutoff_invalid
              && err([](SC& c) { c.lp_cutoff_hz = 0; }) == SurroundError::none
              && err([](SC& c) { c.lp_cutoff_hz = 20000; }) == SurroundError::none,
          "surround validation: delay 0..20 ms, mix 0..1, LP 0 (off) or 200..20000 Hz");

    using namespace ciayn::control;
    ChainConfig cc;
    cc.surround.lp_cutoff_hz = 19900;
    const bool r44 = !check_config(cc, 44100).empty();
    const bool r48 = check_config(cc, 48000).empty();
    DifferentialSurroundConfig sc;
    sc.lp_cutoff_hz = 19900;
    DifferentialSurround s(sc);
    const bool p44 = !s.prepare(44100, block) && s.last_error() == SurroundError::lp_cutoff_above_limit;
    check(r44 && r48 && p44, "LP cutoff must be below 0.45 x rate: 19.9 kHz refused at 44.1 kHz, accepted at 48 kHz");
}

void surround_defaults_v1_path()
{
    DifferentialSurroundConfig v1;
    v1.width = 1.4;
    v1.depth = 0.6;
    auto a_owner = make_surround(v1);
    DifferentialSurround& a = *a_owner;
    auto b_owner = make_surround(v1);
    DifferentialSurround& b = *b_owner;
    const Stereo in = tones(fs / 2);
    const Stereo oa = run(a, in);
    const Stereo ob = run(b, in, block, [&](std::size_t k) {
        if (k == 2)
            b.apply_live(surround_extra(0.0, false, 1.0, 0.0));   // the defaults
    });
    auto d_owner = make_surround({});
    DifferentialSurround& d = *d_owner;
    check(same(oa, ob) && !a.extended() && !b.extended() && d.is_bypassed() && !d.extended(),
          "surround defaults (delay 0, reverse off, mix 1, LP off): the v1 path, bit-identical; neutral = "
          "exact bypass");
}

void surround_sum_invariance()
{
    std::mt19937 rng(11);
    std::uniform_real_distribution<double> u(0, 1);
    const Stereo in = noise(fs * 2, 0.8F, 5);
    bool ok = true;
    double worst = 0.0;
    for (int trial = 0; trial < 6; ++trial) {
        DifferentialSurroundConfig c;
        c.width = 2.0 * u(rng);
        c.depth = u(rng);
        c.delay_ms = 20.0 * u(rng);
        c.reverse = u(rng) < 0.5;
        c.mix = u(rng);
        c.lp_cutoff_hz = u(rng) < 0.3 ? 0.0 : 200.0 + 15000.0 * u(rng);
        auto s_owner = make_surround(c);
    DifferentialSurround& s = *s_owner;
        const Stereo out = run(s, in, block, [&](std::size_t k) {
            if (k % 9 == 4)   // live changes too
                s.apply_live(surround_extra(20 * u(rng), u(rng) < 0.5, u(rng), u(rng) < 0.3 ? 0 : 200 + 19000 * u(rng)));
        });
        for (std::size_t i = 0; i < in.l.size(); ++i) {
            const double e = std::fabs((double(out.l[i]) + out.r[i]) - (double(in.l[i]) + in.r[i]));
            worst = std::max(worst, e);
            ok = ok && e <= 1e-6;
        }
    }
    check(ok, "surround: L + R unchanged for random settings and live changes (max error " + std::to_string(worst) + ")");
}

void surround_reverse_swap()
{
    DifferentialSurroundConfig c;
    c.reverse = true;
    auto s_owner = make_surround(c);
    DifferentialSurround& s = *s_owner;
    const Stereo in = noise(fs / 4, 0.9F, 6);
    const Stereo out = run(s, in);
    bool exact = out.l == in.r && out.r == in.l;
    // Live: after the 20 ms ramp, the same exact swap.
    auto t_owner = make_surround({});
    DifferentialSurround& t = *t_owner;
    const Stereo out2 = run(t, in, block, [&](std::size_t k) {
        if (k == 0)
            t.apply_live(surround_extra(0, true, 1, 0));
    });
    const std::size_t after = ramp_frames(surround_extra_ramp_ms, fs) + 1;
    bool live = true;
    for (std::size_t i = after; i < in.l.size(); ++i)
        live = live && out2.l[i] == in.r[i] && out2.r[i] == in.l[i];
    check(exact && live, "reverse (width 1, depth 0, delay 0, LP off, mix 1): exact L/R swap, prepared and live");
}

void surround_delay_exact()
{
    for (const double ms : {1.0, 5.0, 20.0}) {
        DifferentialSurroundConfig c;
        c.delay_ms = ms;
        auto s_owner = make_surround(c);
    DifferentialSurround& s = *s_owner;
        const auto d = static_cast<std::size_t>(std::llround(ms * fs / 1000.0));
        Stereo in{std::vector<float>(4096, 0.0F), std::vector<float>(4096, 0.0F)};
        const std::size_t n0 = 100;
        in.l[n0] = 1.0F;   // M = S = 0.5 at n0
        const Stereo out = run(s, in);
        bool ok = out.l[n0] == 0.5F && out.r[n0] == 0.5F && out.l[n0 + d] == 0.5F && out.r[n0 + d] == -0.5F;
        for (std::size_t i = 0; i < out.l.size(); ++i)
            if (i != n0 && i != n0 + d)
                ok = ok && out.l[i] == 0.0F && out.r[i] == 0.0F;
        check(ok && s.delay_frames() == d, "side delay " + std::to_string(ms) + " ms = exactly " + std::to_string(d)
                                               + " samples (impulse), mid undelayed");
    }
}

void surround_mix_zero_dry()
{
    DifferentialSurroundConfig c;
    c.width = 1.8;
    c.depth = 0.7;
    c.delay_ms = 7.0;
    c.reverse = true;
    c.lp_cutoff_hz = 1500;
    c.mix = 0.0;
    auto s_owner = make_surround(c);
    DifferentialSurround& s = *s_owner;
    const Stereo in = noise(fs / 4, 0.9F, 8);
    const Stereo out = run(s, in);
    check(same(out, in), "mix 0: exactly the dry input, whatever the other settings");
}

double side_gain(double hz, double lp)
{
    DifferentialSurroundConfig c;
    c.lp_cutoff_hz = lp;
    auto s_owner = make_surround(c);
    DifferentialSurround& s = *s_owner;
    const std::size_t n = fs;
    Stereo in{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const auto x = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * hz * i / fs));
        in.l[i] = x;
        in.r[i] = -x;   // pure side
    }
    const Stereo out = run(s, in);
    // RMS over the second half (a whole number of periods for even Hz).
    double sum = 0.0;
    for (std::size_t i = n / 2; i < n; ++i)
        sum += double(out.l[i]) * out.l[i];
    const double amplitude = std::sqrt(2.0 * sum / static_cast<double>(n - n / 2));
    return 20.0 * std::log10(amplitude / 0.5);
}

void surround_lp_response()
{
    const double fc = 1000.0;
    const double at = side_gain(fc, fc);
    const double below = side_gain(0.98 * fc, fc);
    const double above = side_gain(1.02 * fc, fc);
    check(std::fabs(at + 3.0103) < 0.1 && below > -3.0103 && above < -3.0103,
          "LP: -3 dB at the cutoff (within +/- 2 %), " + std::to_string(at) + " dB at fc");

    // The exact 2nd-order Butterworth response of the bilinear (TPT) design.
    const auto ideal = [](double f, double c) {
        const double r = std::tan(std::numbers::pi * f / fs) / std::tan(std::numbers::pi * c / fs);
        return -10.0 * std::log10(1.0 + r * r * r * r);
    };
    double worst = 0.0;
    for (const double f : {100.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0})
        worst = std::max(worst, std::fabs(side_gain(f, fc) - ideal(f, fc)));
    check(worst < 0.1, "LP: matches the 2nd-order Butterworth response 100 Hz..16 kHz (max deviation "
                           + std::to_string(worst) + " dB)");

    // 12 dB/octave where the frequency warping is negligible.
    const double o8 = side_gain(1600.0, 200.0);
    const double o16 = side_gain(3200.0, 200.0);
    const double pass = side_gain(20.0, 200.0);
    std::cout << "    LP 200 Hz: " << o8 << " dB @8fc, " << o16 << " dB @16fc\n";
    check(std::fabs((o8 - o16) - 12.0) < 0.5 && std::fabs(pass) < 0.05,
          "LP: 12 dB/octave slope, flat passband");
}

void surround_lp_sweep_stable()
{
    DifferentialSurroundConfig c;
    c.lp_cutoff_hz = 200;
    c.depth = 0.5;
    c.delay_ms = 3;
    auto s_owner = make_surround(c);
    DifferentialSurround& s = *s_owner;
    const Stereo in = noise(fs * 2, 1.0F, 9);
    std::size_t k = 0;
    const std::uint32_t ms = fs / 1000;
    Stereo out = in;
    const std::uint64_t before = ciayn::test::rt_violations();
    for (std::size_t pos = 0; pos + ms <= in.l.size(); pos += ms, ++k) {
        const double t = static_cast<double>(k % 200) / 199.0;
        const double hz = (k / 200) % 2 == 0 ? 20.0 * std::pow(1000.0, t) : 20000.0 * std::pow(0.001, t);
        const RtScope rt;
        s.apply_live(surround_extra(3, false, 1, std::max(200.0, std::min(hz, 20000.0))));
        s.process(AudioBlock{out.l.data() + pos, out.r.data() + pos, ms, fs});
    }
    bool ok = true;
    double peak = 0;
    for (std::size_t i = 0; i < out.l.size(); ++i) {
        ok = ok && std::isfinite(out.l[i]) && std::isfinite(out.r[i]);
        peak = std::max({peak, std::fabs(double(out.l[i])), std::fabs(double(out.r[i]))});
    }
    check(ok && peak < 4.0, "LP swept 20 Hz <-> 20 kHz in 1 ms steps on full-scale noise: finite, bounded (peak "
                                + std::to_string(peak) + ")");
    check(ciayn::test::rt_violations() == before, "surround live changes: no allocation or lock on the audio path");
}

void surround_click_free()
{
    struct Case {
        const char* what;
        DifferentialSurroundConfig from;
        LiveUpdate to;
    };
    DifferentialSurroundConfig lp2k;
    lp2k.lp_cutoff_hz = 2000;
    DifferentialSurroundConfig d10;
    d10.delay_ms = 10;
    const Case cases[] = {
        {"delay 0 -> 10 ms", {}, surround_extra(10, false, 1, 0)},
        {"delay 10 -> 2 ms", d10, surround_extra(2, false, 1, 0)},
        {"reverse on", {}, surround_extra(0, true, 1, 0)},
        {"mix 1 -> 0.3", {}, surround_extra(0, false, 0.3, 0)},
        {"LP off -> 2 kHz", {}, surround_extra(0, false, 1, 2000)},
        {"LP 2 kHz -> 300 Hz", lp2k, surround_extra(0, false, 1, 300)},
        {"LP 2 kHz -> off", lp2k, surround_extra(0, false, 1, 0)},
    };
    const Stereo in = tones(fs);
    const std::size_t at = 40 * block;
    for (const Case& c : cases) {
        auto s_owner = make_surround(c.from);
    DifferentialSurround& s = *s_owner;
        const Stereo out = run(s, in, block, [&](std::size_t k) {
            if (k * block == at)
                s.apply_live(c.to);
        });
        const double before = max_delta(out, at - 20 * block, at);
        const double after = max_delta(out, at + 20 * block, at + 40 * block);
        const double during = max_delta(out, at, at + 20 * block);
        const double bound = 1.5 * std::max(before, after);
        check(during <= bound, std::string("click-free live change, ") + c.what + ": max step "
                                   + std::to_string(during) + " <= 1.5 x steady " + std::to_string(bound / 1.5));
    }
}

} // namespace

int main()
{
    limiter_balance_law();
    limiter_defaults_v1_path();
    limiter_ceiling_guarantee();
    limiter_gain_ramp();
    limiter_off_ignores_output();
    surround_validation();
    surround_defaults_v1_path();
    surround_sum_invariance();
    surround_reverse_swap();
    surround_delay_exact();
    surround_mix_zero_dry();
    surround_lp_response();
    surround_lp_sweep_stable();
    surround_click_free();
    return ciayn::test::finish("effect controls (v1.1)");
}
