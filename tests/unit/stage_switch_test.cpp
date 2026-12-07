// SPDX-License-Identifier: GPL-3.0-or-later
// v1.1 effect switches (AudioProcessorChain live stage ON/OFF):
//   * constant chain latency for all 32 switch combinations, also during
//     transitions;
//   * a switched-off stage is replaced by an exact (bit-identical) delay of
//     its latency: EQ at several tap counts, limiter at 0/5/20 ms lookahead,
//     44.1 and 48 kHz; one single arrival through the whole chain;
//   * transitions are exactly g * processed + (1 - g) * compensated dry, with
//     the processed signal from a freshly started instance after a re-arm
//     (no stale state), click metric and HF residual bounds, reversals;
//   * no stale reverb tail after re-enabling;
//   * a stage that is off settles its pending ramps / EQ crossfade;
//   * 10,000 random toggles: finite, bounded, latency constant, no
//     allocation or lock on the audio path;
//   * limiter off = the compensated dry signal, whatever its settings.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/dsp/audio_processor_chain.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/fir_design.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include "rt_guard.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <random>
#include <vector>

namespace {

using namespace ciayn::dsp;
using ciayn::test::check;

constexpr std::uint32_t block = 256;

struct Stereo {
    std::vector<float> l;
    std::vector<float> r;
};

Stereo sine(std::size_t n, std::uint32_t fs, double hz = 1000.0, double amp = 0.5)
{
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / fs;
        s.l[i] = static_cast<float>(amp * std::sin(2 * std::numbers::pi * hz * t));
        s.r[i] = static_cast<float>(amp * std::sin(2 * std::numbers::pi * hz * t + 0.7));
    }
    return s;
}

// Stereo, decorrelated, content across the band (exercises every effect).
Stereo tones(std::size_t n, std::uint32_t fs, float amp = 0.25F)
{
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / fs;
        s.l[i] = amp * static_cast<float>(std::sin(2 * std::numbers::pi * 440 * t)
                                          + 0.5 * std::sin(2 * std::numbers::pi * 3100 * t));
        s.r[i] = amp * static_cast<float>(std::sin(2 * std::numbers::pi * 660 * t + 1.0)
                                          + 0.4 * std::sin(2 * std::numbers::pi * 7000 * t));
    }
    return s;
}

Stereo noise(std::size_t n, std::uint32_t seed, float amp)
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

// Processes [from, to) of `io` in blocks through `p`, inside an RtScope.
// before(offset) runs between blocks on the "audio thread".
template <typename P, typename F>
void run(P& p, Stereo& io, std::uint32_t fs, std::size_t from, std::size_t to, F before)
{
    for (std::size_t off = from; off < to; off += block) {
        const RtScope rt;
        before(off);
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(block, to - off));
        p.process(AudioBlock{io.l.data() + off, io.r.data() + off, n, fs});
    }
}

template <typename P>
void run(P& p, Stereo& io, std::uint32_t fs)
{
    run(p, io, fs, 0, io.l.size(), [](std::size_t) {});
}

// The demo preset's configurations (all five effects active).
struct Configs {
    FirEqualizerConfig eq;
    ClarityConfig clarity;
    DifferentialSurroundConfig surround;
    ReverbConfig reverb;
    MasterLimiterConfig limiter;
};

Configs demo()
{
    EffectChain c;
    static_cast<void>(ciayn::backend::apply_preset(c, ciayn::backend::Preset::demo));
    return {c.equalizer().config(), c.clarity().config(), c.surround().config(), c.reverb().config(),
            c.limiter().config()};
}

void configure(EffectChain& c, const Configs& k)
{
    static_cast<void>(c.equalizer().set_config(k.eq));
    static_cast<void>(c.clarity().set_config(k.clarity));
    static_cast<void>(c.surround().set_config(k.surround));
    static_cast<void>(c.reverb().set_config(k.reverb));
    static_cast<void>(c.limiter().set_config(k.limiter));
}

LiveUpdate stage_enable(std::size_t stage, bool on)
{
    LiveUpdate u;
    u.target = LiveTarget::stage_enable;
    u.v[0] = static_cast<double>(stage);
    u.v[1] = on ? 1.0 : 0.0;
    return u;
}

// One effect in a chain of its own (the unit under test for transitions).
template <typename T>
struct Single {
    T effect;
    AudioProcessorChain chain;
    explicit Single(const auto& config) : effect(config)
    {
        static_cast<void>(chain.add_stage(effect, "x"));
    }
    bool prepare(std::uint32_t fs) { return chain.prepare(fs, block); }
};

double max_d2(const std::vector<float>& x, std::size_t lo, std::size_t hi)
{
    double m = 0.0;
    for (std::size_t i = std::max<std::size_t>(lo, 2); i < std::min(hi, x.size()); ++i)
        m = std::max(m, std::fabs(double(x[i]) - 2.0 * double(x[i - 1]) + double(x[i - 2])));
    return m;
}

// 4th-order Butterworth high-pass (12 kHz) of x, run from its start.
std::vector<double> highpass(const std::vector<float>& x, std::uint32_t fs)
{
    // Two cascaded RBJ high-pass biquads, Q of a 4th-order Butterworth.
    const double f0 = 12000.0;
    std::vector<double> y(x.begin(), x.end());
    for (const double q : {0.54119610, 1.30656296}) {
        const double w = 2 * std::numbers::pi * f0 / fs;
        const double alpha = std::sin(w) / (2 * q);
        const double c = std::cos(w);
        const double a0 = 1 + alpha;
        const double b0 = (1 + c) / 2 / a0, b1 = -(1 + c) / a0, b2 = (1 + c) / 2 / a0;
        const double a1 = -2 * c / a0, a2 = (1 - alpha) / a0;
        double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
        for (double& v : y) {
            const double out = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
            x2 = x1;
            x1 = v;
            y2 = y1;
            y1 = out;
            v = out;
        }
    }
    return y;
}

// ---------------------------------------------------------------------
// 1. Constant latency, 32 combinations, at several EQ and limiter sizes.

void constant_latency()
{
    bool constant = true, during = true;
    int combos = 0;
    for (const std::uint32_t fs : {44100U, 48000U}) {
        for (const std::uint32_t taps : {63U, 1023U, 2047U}) {
            for (const double la : {0.0, 5.0, 20.0}) {
                EffectChain c;
                Configs k = demo();
                k.eq.tap_count = taps;
                k.limiter.lookahead_ms = la;
                configure(c, k);
                if (!c.prepare(fs, block)) {
                    constant = false;
                    continue;
                }
                const std::uint32_t total = c.latency_samples();
                const std::uint32_t expect = (taps - 1) / 2 + static_cast<std::uint32_t>(std::llround(la * fs / 1000.0));
                constant = constant && total == expect;
                Stereo s = tones(block * 4, fs);
                for (unsigned mask = 0; mask < 32; ++mask) {
                    ++combos;
                    // Live: switch to the combination, check while it moves.
                    for (std::size_t st = 0; st < effect_stage_count; ++st) {
                        const RtScope rt;
                        c.apply_live(stage_enable(st, (mask >> st) & 1U));
                    }
                    during = during && c.latency_samples() == total;
                    run(c, s, fs, 0, s.l.size(), [&](std::size_t) { during = during && c.latency_samples() == total; });
                    // Stopped: the same combination configured directly.
                    for (std::size_t st = 0; st < effect_stage_count; ++st)
                        static_cast<void>(c.set_enabled(static_cast<EffectStage>(st), (mask >> st) & 1U));
                    constant = constant && c.latency_samples() == total;
                }
            }
        }
    }
    std::cout << "    " << combos << " combinations checked\n";
    check(constant, "latency: (taps-1)/2 + lookahead for all 32 switch combinations (3 tap counts x 3 lookaheads x 2 rates)");
    check(during, "latency: unchanged before, during and after every live transition");
}

// ---------------------------------------------------------------------
// 2. Exact compensation: a switched-off stage = its input delayed by
//    exactly its latency, bit-identical.

template <typename T, typename C>
bool off_is_exact_delay(const C& config, std::uint32_t fs, std::uint32_t expected_latency)
{
    Single<T> s(config);
    s.chain.set_enabled(0, false);
    if (!s.prepare(fs) || s.chain.latency_samples() != expected_latency)
        return false;
    const Stereo in = noise(fs / 2, 7, 1.5F);   // also above any ceiling
    Stereo out = in;
    run(s.chain, out, fs);
    const std::size_t L = expected_latency;
    for (std::size_t i = 0; i < in.l.size(); ++i) {
        const float el = i >= L ? in.l[i - L] : 0.0F;
        const float er = i >= L ? in.r[i - L] : 0.0F;
        if (out.l[i] != el || out.r[i] != er)
            return false;
    }
    return true;
}

void exact_compensation()
{
    const Configs k = demo();
    bool eq = true, lim = true, zero = true;
    for (const std::uint32_t fs : {44100U, 48000U}) {
        for (const std::uint32_t taps : {63U, 511U, 1023U, 2047U}) {
            FirEqualizerConfig c = k.eq;
            c.tap_count = taps;
            eq = eq && off_is_exact_delay<FirEqualizer>(c, fs, (taps - 1) / 2);
        }
        for (const double la : {0.0, 5.0, 20.0}) {
            MasterLimiterConfig c = k.limiter;
            c.lookahead_ms = la;
            lim = lim && off_is_exact_delay<MasterLimiter>(c, fs, static_cast<std::uint32_t>(std::llround(la * fs / 1000.0)));
        }
        zero = zero && off_is_exact_delay<ClarityEnhancer>(k.clarity, fs, 0)
               && off_is_exact_delay<DifferentialSurround>(k.surround, fs, 0)
               && off_is_exact_delay<StereoReverb>(k.reverb, fs, 0);
    }
    check(eq, "EQ off: bit-exact delay of (taps-1)/2 (63, 511, 1023, 2047 taps; 44.1/48 kHz)");
    check(lim, "limiter off: bit-exact delay of the lookahead (0, 5, 20 ms; 44.1/48 kHz), never limited");
    check(zero, "clarity / surround / reverb off: bit-exact pass-through (latency 0)");

    // Whole chain, all off: one bit-exact delay of the total latency.
    EffectChain c;
    configure(c, k);
    for (std::size_t st = 0; st < effect_stage_count; ++st)
        static_cast<void>(c.set_enabled(static_cast<EffectStage>(st), false));
    static_cast<void>(c.prepare(48000, block));
    const std::size_t L = c.latency_samples();
    const Stereo in = noise(48000 / 2, 11, 1.0F);
    Stereo out = in;
    run(c, out, 48000);
    bool all_off = true;
    for (std::size_t i = 0; i < in.l.size(); ++i)
        all_off = all_off && out.l[i] == (i >= L ? in.l[i - L] : 0.0F) && out.r[i] == (i >= L ? in.r[i - L] : 0.0F);
    check(all_off && L == 511 + 240, "all five off: the input delayed by exactly 751 samples, bit-exact");
}

// 3. No double latency: an impulse through the neutral chain arrives once,
//    at the constant total latency, for every combination.
void single_arrival()
{
    bool ok = true;
    for (unsigned mask = 0; mask < 32; ++mask) {
        EffectChain c;
        static_cast<void>(ciayn::backend::apply_preset(c, ciayn::backend::Preset::neutral));
        for (std::size_t st = 0; st < effect_stage_count; ++st)
            static_cast<void>(c.set_enabled(static_cast<EffectStage>(st), (mask >> st) & 1U));
        static_cast<void>(c.prepare(48000, block));
        const std::size_t L = c.latency_samples();
        Stereo s{std::vector<float>(4096, 0.0F), std::vector<float>(4096, 0.0F)};
        s.l[100] = 0.5F;
        s.r[100] = -0.5F;
        run(c, s, 48000);
        std::size_t arg = 0;
        double other = 0.0;
        for (std::size_t i = 0; i < s.l.size(); ++i)
            if (std::fabs(s.l[i]) > std::fabs(s.l[arg]))
                arg = i;
        for (std::size_t i = 0; i < s.l.size(); ++i)
            if (i != arg)
                other = std::max(other, double(std::fabs(s.l[i])));
        const bool one = arg == 100 + L && std::fabs(s.l[arg] - 0.5F) < 1e-3F && other < 1e-3;
        if (!one)
            std::cout << "    mask " << mask << ": arrival " << arg << " (expected " << 100 + L << "), other " << other << "\n";
        ok = ok && one && L == 751;
    }
    check(ok, "impulse: exactly one arrival at 751 samples for all 32 combinations (no double latency)");
}

// ---------------------------------------------------------------------
// 4. Transitions: identity with reference chains, fresh state, clicks.

template <typename T>
std::uint32_t warmup_of(const T& prepared)
{
    if constexpr (requires { prepared.warmup_frames(); })
        return prepared.warmup_frames();
    else
        return 0U;
}

struct Transition {
    bool identity{true};   // out == g*wet + (1-g)*dry
    double d2_ratio{0.0};  // click metric vs. the two steady states
    // HF residual outside the steady-state content: peak of
    // HP(out) - [g*HP(on) + (1-g)*HP(dry)] in the window, with "on" an
    // instance that was never switched (so a start-up transient left after
    // a re-arm counts as residual).
    double hf{0.0};
};

// Single-stage transition. At block `at` the stage is switched to `on_to`
// (from the opposite state), and back after `reverse_after` frames (block
// aligned) if given. The expected output is g * wet + (1 - g) * dry, with
// dry = the input delayed by the stage latency and wet = an always-on
// reference: for a switch-on, a FRESH instance fed from the re-arm point
// (proves the re-armed stage carries no stale state).
template <typename T, typename C>
Transition transition(const C& config, std::uint32_t fs, const Stereo& in, std::size_t at, bool on_to,
                      std::size_t reverse_after = SIZE_MAX)
{
    Transition r;
    Single<T> t(config);
    t.chain.set_enabled(0, !on_to);
    static_cast<void>(t.prepare(fs));
    const std::size_t L = t.chain.latency_samples();
    const std::uint32_t warm = on_to ? warmup_of(t.effect) : 0U;

    Single<T> w(config);
    static_cast<void>(w.prepare(fs));
    Stereo wet = in;
    if (on_to) {
        Stereo tail{std::vector<float>(in.l.begin() + static_cast<long>(at), in.l.end()),
                    std::vector<float>(in.r.begin() + static_cast<long>(at), in.r.end())};
        run(w.chain, tail, fs);
        std::fill(wet.l.begin(), wet.l.end(), 0.0F);
        std::fill(wet.r.begin(), wet.r.end(), 0.0F);
        std::copy(tail.l.begin(), tail.l.end(), wet.l.begin() + static_cast<long>(at));
        std::copy(tail.r.begin(), tail.r.end(), wet.r.begin() + static_cast<long>(at));
    } else {
        run(w.chain, wet, fs);
    }

    Stereo out = in;
    run(t.chain, out, fs, 0, in.l.size(), [&](std::size_t off) {
        if (off == at)
            t.chain.set_enabled_live(0, on_to);
        if (reverse_after != SIZE_MAX && off == at + reverse_after)
            t.chain.set_enabled_live(0, !on_to);
    });

    // The expected gain schedule (the chain's documented behaviour): a
    // 15 ms linear ramp smoothed by a 5 ms moving average.
    const std::uint32_t frames = ramp_frames(stage_switch_linear_ms, fs);
    const std::uint32_t avg = ramp_frames(stage_switch_smooth_ms, fs);
    std::vector<double> gains(in.l.size());
    ParamRamp g;
    g.set(on_to ? 0.0 : 1.0);
    std::vector<double> window(avg, g.value());
    std::size_t wpos = 0;
    std::uint32_t warm_left = 0;
    bool active = false;
    double worst = 0.0;
    auto smooth = [&](double linear) {
        window[wpos] = linear;
        wpos = (wpos + 1) % avg;
        double sum = 0.0;
        for (const double v : window)
            sum += v;
        return sum / avg;
    };
    for (std::size_t i = 0; i < in.l.size(); ++i) {
        if (i == at) {
            active = true;
            if (on_to) {
                warm_left = warm;
                g.start(1.0, frames);
            } else {
                g.start(0.0, frames);
            }
        }
        if (reverse_after != SIZE_MAX && i == at + reverse_after) {
            if (on_to && warm_left != 0) {
                warm_left = 0;   // switched off during the warm-up: off at once
                g.set(0.0);
                std::fill(window.begin(), window.end(), 0.0);
            } else {
                g.start(on_to ? 0.0 : 1.0, frames);
            }
        }
        double gv = 0.0;
        if (!active) {
            gv = g.value();
        } else if (warm_left != 0) {
            --warm_left;
            gv = smooth(g.value());
        } else {
            gv = smooth(g.next());
        }
        gains[i] = gv;
        const double dl = i >= L ? in.l[i - L] : 0.0;
        const double dr = i >= L ? in.r[i - L] : 0.0;
        worst = std::max({worst, std::fabs(out.l[i] - (gv * wet.l[i] + (1.0 - gv) * dl)),
                          std::fabs(out.r[i] - (gv * wet.r[i] + (1.0 - gv) * dr))});
    }
    r.identity = worst <= 2e-6;
    if (!r.identity)
        std::cout << "    identity error " << worst << "\n";

    Stereo dry = in;
    for (std::size_t i = 0; i < in.l.size(); ++i) {
        dry.l[i] = i >= L ? in.l[i - L] : 0.0F;
        dry.r[i] = i >= L ? in.r[i - L] : 0.0F;
    }
    Single<T> never(config);   // never switched: the steady "on" signal
    static_cast<void>(never.prepare(fs));
    Stereo steady = in;
    run(never.chain, steady, fs);
    const std::size_t lo = at;
    const std::size_t hi = std::min(in.l.size(), at + warm + 2 * frames + fs / 50
                                                     + (reverse_after == SIZE_MAX ? 0 : reverse_after));
    for (int ch = 0; ch < 2; ++ch) {
        const auto& o = ch ? out.r : out.l;
        // Wet reference from the end of its own start-up (warm-up).
        const double ref = std::max(max_d2(ch ? wet.r : wet.l, at + warm, hi), max_d2(ch ? dry.r : dry.l, lo, hi));
        r.d2_ratio = std::max(r.d2_ratio, ref > 0 ? max_d2(o, lo, hi) / ref : 0.0);
        const std::vector<double> ho = highpass(o, fs);
        const std::vector<double> hs = highpass(ch ? steady.r : steady.l, fs);
        const std::vector<double> hd = highpass(ch ? dry.r : dry.l, fs);
        for (std::size_t i = lo; i < hi; ++i)
            r.hf = std::max(r.hf, std::fabs(ho[i] - (gains[i] * hs[i] + (1.0 - gains[i]) * hd[i])));
    }
    return r;
}

void transitions()
{
    const Configs k = demo();
    const std::uint32_t fs = 48000;
    const Stereo sig = sine(fs, fs, 1000.0, 0.5);   // -6 dBFS 1 kHz
    const Stereo mix = tones(fs, fs);
    const Stereo loud = tones(fs, fs, 0.9F);         // above the limiter ceiling
    const std::size_t at = block * 40;

    bool identity = true, clicks = true, hf = true;
    auto all = [&](const char* name, auto tag, const auto& cfg) {
        using T = typename decltype(tag)::type;
        const Transition on = transition<T>(cfg, fs, sig, at, true);
        const Transition off = transition<T>(cfg, fs, sig, at, false);
        const Transition rev_warm = transition<T>(cfg, fs, sig, at, true, 2 * block);     // EQ: in the warm-up
        const Transition rev_mid_on = transition<T>(cfg, fs, sig, at, true, 6 * block);  // EQ: mid crossfade
        const Transition rev_early = transition<T>(cfg, fs, sig, at, false, block);       // early in the fade
        const Transition rev_late = transition<T>(cfg, fs, sig, at, false, 3 * block);    // late in the fade
        const Transition t_on = transition<T>(cfg, fs, mix, at, true);
        const Transition t_off = transition<T>(cfg, fs, mix, at, false);
        const Transition l_on = transition<T>(cfg, fs, loud, at, true);
        for (const Transition* t : {&on, &off, &rev_warm, &rev_mid_on, &rev_early, &rev_late, &t_on, &t_off, &l_on})
            identity = identity && t->identity;
        for (const Transition* t : {&on, &off, &rev_warm, &rev_mid_on, &rev_early, &rev_late}) {
            clicks = clicks && t->d2_ratio <= 1.5;
            hf = hf && t->hf <= 1e-4;
        }
        const double worst_hf = std::max({on.hf, off.hf, rev_warm.hf, rev_mid_on.hf, rev_early.hf, rev_late.hf, 1e-12});
        std::cout << "    " << name << ": click metric on " << on.d2_ratio << "x, off " << off.d2_ratio
                  << "x, reversals " << rev_warm.d2_ratio << "/" << rev_mid_on.d2_ratio << "/" << rev_early.d2_ratio
                  << "/" << rev_late.d2_ratio << "x; HF residual peak " << 20 * std::log10(worst_hf) << " dBFS\n";
    };
    all("equalizer", std::type_identity<FirEqualizer>{}, k.eq);
    all("clarity", std::type_identity<ClarityEnhancer>{}, k.clarity);
    all("surround", std::type_identity<DifferentialSurround>{}, k.surround);
    all("limiter", std::type_identity<MasterLimiter>{}, k.limiter);
    check(identity, "transitions: output == g*processed + (1-g)*compensated dry, processed = a fresh instance "
                    "from the re-arm point (EQ, clarity, surround, limiter; sine, tones, limited tones)");
    check(clicks, "transitions and reversals (warm-up, mid, early, late): click metric <= 1.5x the steady states");
    check(hf, "transitions and reversals: HF residual (> 12 kHz, outside the steady-state content) of a -6 dBFS "
              "1 kHz sine <= -80 dBFS");
}

// 5. Reverb: the tail frozen while off is never played; click-free.
void reverb_no_stale_tail()
{
    const Configs k = demo();
    const std::uint32_t fs = 48000;
    check(k.reverb.wet > 0.0, "demo preset: reverb wet > 0 (the tail case is exercised)");
    Single<StereoReverb> s(k.reverb);
    static_cast<void>(s.prepare(fs));
    const std::size_t n = 3 * fs;
    Stereo io{std::vector<float>(n, 0.0F), std::vector<float>(n, 0.0F)};
    const Stereo burst = noise(fs / 4, 3, 0.5F);
    std::copy(burst.l.begin(), burst.l.end(), io.l.begin());
    std::copy(burst.r.begin(), burst.r.end(), io.r.begin());
    const std::size_t off_at = block * 120;   // ~0.64 s: the tail is ringing
    const std::size_t on_at = block * 300;    // ~1.6 s
    std::size_t clear_blocks = 0;
    run(s.chain, io, fs, 0, n, [&](std::size_t off) {
        if (off == off_at)
            s.chain.set_enabled_live(0, false);
        if (off == on_at)
            s.chain.set_enabled_live(0, true);
        if (off > on_at && s.effect.is_clearing())
            ++clear_blocks;
    });
    double tail_before = 0.0, after = 0.0;
    for (std::size_t i = fs / 4; i < off_at; ++i)
        tail_before = std::max(tail_before, double(std::fabs(io.l[i])));
    for (std::size_t i = on_at; i < n; ++i)
        after = std::max({after, double(std::fabs(io.l[i])), double(std::fabs(io.r[i]))});
    std::cout << "    tail before switch-off " << tail_before << ", after re-enable " << after << " (cleared in "
              << clear_blocks + 1 << " blocks of <= " << StereoReverb::clear_chunk_floats << " floats)\n";
    check(tail_before > 1e-3 && after == 0.0,
          "reverb: the tail frozen while off is never played after re-enable (silence in, exact silence out)");

    // Click metric of a reverb switch on a sine (dry-only clear, wet fade).
    const Stereo sig = sine(fs, fs, 1000.0, 0.5);
    Single<StereoReverb> t(k.reverb), ref_on(k.reverb);
    static_cast<void>(t.prepare(fs));
    static_cast<void>(ref_on.prepare(fs));
    Stereo out = sig, on = sig;
    run(ref_on.chain, on, fs);
    const std::size_t at = block * 40;
    run(t.chain, out, fs, 0, sig.l.size(), [&](std::size_t off) {
        if (off == at)
            t.chain.set_enabled_live(0, false);
        if (off == at + 8 * block)
            t.chain.set_enabled_live(0, true);
    });
    const std::size_t lo = at, hi = at + fs / 2;
    double ratio = 0.0;
    for (int ch = 0; ch < 2; ++ch) {
        const double ref = std::max(max_d2(ch ? on.r : on.l, lo, hi), max_d2(ch ? sig.r : sig.l, lo, hi));
        ratio = std::max(ratio, max_d2(ch ? out.r : out.l, lo, hi) / ref);
    }
    std::cout << "    reverb off/on click metric " << ratio << "x\n";
    check(ratio <= 1.5, "reverb off -> on (clear, wet fade-in): click metric <= 1.5x the steady states");
}

// 6. A stage that is off settles pending ramps and EQ crossfades, so the
//    control side is never stalled.
void settle_while_off()
{
    const Configs k = demo();
    const std::uint32_t fs = 48000;
    EffectChain c;
    configure(c, k);
    static_cast<void>(c.prepare(fs, block));
    Stereo s = tones(block * 40, fs);
    std::size_t step = 0;
    auto blocks = [&](std::size_t count, auto before) {
        const std::size_t from = step * block;
        step += count;
        run(c, s, fs, from, step * block, before);
    };
    blocks(4, [&](std::size_t) {
        c.apply_live(stage_enable(0, false));
        c.apply_live(stage_enable(1, false));
        c.apply_live(stage_enable(2, false));
        c.apply_live(stage_enable(4, false));
    });
    blocks(6, [](std::size_t) {});   // transitions complete (20 ms)
    const bool off = c.stage_state(EffectStage::equalizer) == StageState::off
                     && c.stage_state(EffectStage::limiter) == StageState::off;

    // EQ: publish a new design while the EQ is off.
    FirEqualizer& eq = c.equalizer();
    FirEqualizerConfig boost = k.eq;
    boost.bands = {{2000.0, 4.0, 1.0}};
    std::vector<float> h;
    static_cast<void>(design_fir_equalizer(boost, fs, h));
    const int slot = eq.find_free_slot();
    const bool filled = eq.fill_slot(slot, h, boost);
    const std::uint32_t gen = eq.publish_slot(slot);
    LiveUpdate sw;
    sw.target = LiveTarget::eq_switch;
    sw.v[0] = slot;
    sw.v[1] = gen;
    LiveUpdate ceil;
    ceil.target = LiveTarget::limiter_ceiling;
    ceil.v[0] = MasterLimiter::ceiling_linear_for(-6.0);
    LiveUpdate boosts;
    boosts.target = LiveTarget::clarity_boosts;
    boosts.v[0] = 0.5;
    boosts.v[1] = 0.25;
    LiveUpdate width;
    width.target = LiveTarget::surround_width;
    width.v[0] = 1.6;
    blocks(1, [&](std::size_t) {
        c.apply_live(sw);
        c.apply_live(ceil);
        c.apply_live(boosts);
        c.apply_live(width);
    });
    check(off && filled && !eq.crossfading() && eq.can_publish()
              && eq.slot_state(slot) == FirEqualizer::SlotState::active,
          "EQ off: a published design is taken over at once (no crossfade left, can_publish() again)");
    check(!c.limiter().ceiling_ramping() && c.limiter().ceiling_linear() == ceil.v[0] && !c.clarity().ramping()
              && !c.surround().ramping(),
          "limiter / clarity / surround off: ramps land on their targets within one block");
}

// 7. Safe re-enable sequence, observed through the published state.
void reenable_sequence()
{
    const Configs k = demo();
    const std::uint32_t fs = 48000;
    Single<FirEqualizer> s(k.eq);
    s.chain.set_enabled(0, false);
    static_cast<void>(s.prepare(fs));
    const std::uint32_t warm = s.effect.warmup_frames();
    Stereo io = tones(block * 30, fs);
    bool sequence = s.chain.published_state(0) == StageState::off;
    bool warm_start = false, warm_gain_zero = true, monotonic = true;
    double last_g = 0.0;
    std::vector<StageState> seen;
    run(s.chain, io, fs, 0, io.l.size(), [&](std::size_t off) {
        if (off == 2 * block) {
            s.chain.set_enabled_live(0, true);
            warm_start = s.chain.stage_state(0) == StageState::turning_on && s.chain.warmup_remaining(0) == warm
                         && s.chain.switch_gain(0) == 0.0;
        }
        if (off > 2 * block) {
            if (s.chain.warmup_remaining(0) != 0)
                warm_gain_zero = warm_gain_zero && s.chain.switch_gain(0) == 0.0;
            monotonic = monotonic && s.chain.switch_gain(0) >= last_g;
            last_g = s.chain.switch_gain(0);
        }
        if (seen.empty() || seen.back() != s.chain.published_state(0))
            seen.push_back(s.chain.published_state(0));
    });
    sequence = sequence && seen.size() == 3 && seen[0] == StageState::off && seen[1] == StageState::turning_on
               && seen[2] == StageState::on && s.chain.switch_gain(0) == 1.0;
    check(warm_start && warm == k.eq.tap_count - 1,
          "re-enable: re-armed, warm-up = warmup_frames() (EQ: taps - 1), crossfade gain 0");
    check(warm_gain_zero && monotonic && sequence,
          "re-enable: published off -> turning_on -> on; gain 0 during the warm-up, then rising to 1");
}

// 8. 10,000 random toggles under live processing.
void random_toggles()
{
    Configs k = demo();
    k.eq.tap_count = 255;   // keeps the run short in Debug builds; sizes are covered above
    const std::uint32_t fs = 48000;
    EffectChain c;
    configure(c, k);
    static_cast<void>(c.prepare(fs, block));
    const std::uint32_t latency = c.latency_samples();
    std::mt19937 rng(20261207);
    std::uniform_int_distribution<int> stage(0, static_cast<int>(effect_stage_count) - 1);
    std::uniform_int_distribution<int> onoff(0, 1);
    std::uniform_int_distribution<int> gap(0, 3);
    const Stereo src = tones(fs * 2, fs, 0.5F);
    Stereo buf{std::vector<float>(block), std::vector<float>(block)};
    std::size_t pos = 0;
    bool ok = true, lat = true;
    double worst_us = 0.0;
    std::array<bool, effect_stage_count> want{true, true, true, true, true};
    const std::uint64_t before = ciayn::test::rt_violations();
    auto one_block = [&](const LiveUpdate* u) {
        std::copy_n(src.l.begin() + static_cast<long>(pos), block, buf.l.begin());
        std::copy_n(src.r.begin() + static_cast<long>(pos), block, buf.r.begin());
        pos = (pos + block) % (src.l.size() - block);
        const auto t0 = std::chrono::steady_clock::now();
        {
            const RtScope rt;
            if (u != nullptr)
                c.apply_live(*u);
            c.process(AudioBlock{buf.l.data(), buf.r.data(), block, fs});
        }
        worst_us = std::max(worst_us, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        for (std::size_t i = 0; i < block; ++i)
            ok = ok && std::isfinite(buf.l[i]) && std::isfinite(buf.r[i]) && std::fabs(buf.l[i]) < 4.0F
                 && std::fabs(buf.r[i]) < 4.0F;
        lat = lat && c.latency_samples() == latency;
    };
    for (int n = 0; n < 10000; ++n) {
        const auto st = static_cast<std::size_t>(stage(rng));
        const bool on = onoff(rng) != 0;
        want[st] = on;
        const LiveUpdate u = stage_enable(st, on);
        one_block(&u);
        for (int g = gap(rng); g > 0; --g)
            one_block(nullptr);
    }
    for (int i = 0; i < 400; ++i)   // settle: crossfades, warm-ups and any reverb clear
        one_block(nullptr);
    bool states = true;
    for (std::size_t st = 0; st < effect_stage_count; ++st)
        states = states && c.stage_state(static_cast<EffectStage>(st)) == (want[st] ? StageState::on : StageState::off);
    const std::uint64_t violations = ciayn::test::rt_violations() - before;
    std::cout << "    worst block time " << worst_us << " us (" << block << " frames), RT guard "
              << (ciayn::test::rt_guard_active() ? "active" : "inactive") << ", violations " << violations << "\n";
    check(ok, "10,000 random live toggles: output finite and bounded");
    check(lat, "10,000 random live toggles: latency constant");
    check(states, "10,000 random live toggles: every stage settles in the last requested state");
    check(violations == 0, "10,000 random live toggles: no allocation or lock on the audio path");
}

// 9. Live routing: invalid stage_enable updates are ignored.
void invalid_updates()
{
    EffectChain c;
    static_cast<void>(c.prepare(48000, block));
    LiveUpdate u = stage_enable(0, false);
    bool ok = true;
    for (const double bad : {5.0, -1.0, 1e9, std::nan("")}) {
        u.v[0] = bad;
        const RtScope rt;
        c.apply_live(u);
    }
    for (std::size_t st = 0; st < effect_stage_count; ++st)
        ok = ok && c.stage_state(static_cast<EffectStage>(st)) == StageState::on;
    check(ok, "stage_enable with an invalid stage index (5, -1, 1e9, NaN): ignored");
}

} // namespace

int main()
{
    constant_latency();
    exact_compensation();
    single_arrival();
    transitions();
    reverb_no_stale_tail();
    settle_while_off();
    reenable_sequence();
    random_toggles();
    invalid_updates();
    return ciayn::test::finish("stage switch");
}
