// SPDX-License-Identifier: GPL-3.0-or-later
// CiAYN 1.2: the limiter (the chain's protection stage) never fades out
// while another effect is fading out.
//
// Switching the limiter off together with other effects used to start all
// fades at once; the half-faded limiter then passed part of a still-processed
// signal unprotected (a swell above both the start and the end level, large
// at the 1.2 maxima: width 5, dry 2.0). Now the limiter stays fully on until
// every other fade-out has completed, then fades out over the usual 20 ms.
//
//   * single switching is unchanged: a generic chain with and without the
//     rule renders bit-identically for every single-stage sequence
//     (off, on, mid-fade reversals, a toggle every block), and the limiter
//     alone fades exactly like any other stage;
//   * simultaneous switch-off, for every subset of the other four effects
//     with the limiter, at the 1.2 maxima, in both request orders: the
//     limiter gain stays exactly 1 while another stage is turning off,
//     |out| <= ceiling for every sample meanwhile (this is what removes the
//     swell), and for every sample |out| <= max(|L|, |D|) (L: limiter kept
//     on, D: limiter off from the start, same other switches); the
//     transition is click-free by the combination matrix's criterion (max
//     step <= 1.5 x steady, on its smooth signal and windows); both request
//     orders render identically;
//   * rapid reversals: the limiter switched back on while deferred never
//     leaves gain 1; another effect switched back on mid-fade releases the
//     limiter once nothing is turning off; repeated toggling never starts
//     the limiter's fade while another stage is turning off; the final
//     states are always the requested ones.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/dsp/audio_processor_chain.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/gain_processor.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace {

namespace dsp = ciayn::dsp;
namespace control = ciayn::control;
using ciayn::test::check;
using dsp::EffectStage;
using dsp::StageState;

constexpr std::uint32_t fs = 48000;
constexpr std::uint32_t block = 256;
constexpr std::size_t kLimiter = static_cast<std::size_t>(EffectStage::limiter);

struct Stereo {
    std::vector<float> l, r;
};

Stereo program(std::size_t n)
{
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> d(-0.25F, 0.25F);
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / fs;
        s.l[i] = static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 220 * t)
                                    + 0.1 * std::sin(2 * std::numbers::pi * 1700 * t)) + d(rng);
        s.r[i] = static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 330 * t + 1)
                                    + 0.1 * std::sin(2 * std::numbers::pi * 2600 * t)) + d(rng);
    }
    return s;
}

// The combination matrix's smooth signal (the click-free criterion is
// defined on it: steps of a smooth signal reveal discontinuities).
Stereo tones(std::size_t n)
{
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / fs;
        s.l[i] = static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 220 * t) + 0.1 * std::sin(2 * std::numbers::pi * 1700 * t));
        s.r[i] = static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 330 * t + 1) + 0.1 * std::sin(2 * std::numbers::pi * 2600 * t));
    }
    return s;
}

// Frames of the block starting at `pos` (the last block may be shorter).
std::uint32_t frames(const Stereo& s, std::size_t pos)
{
    return static_cast<std::uint32_t>(std::min<std::size_t>(block, s.l.size() - pos));
}

double max_step(const Stereo& s, std::size_t from, std::size_t to)
{
    double d = 0;
    for (std::size_t i = std::max<std::size_t>(from, 1); i < to; ++i)
        d = std::max({d, std::fabs(double(s.l[i]) - s.l[i - 1]), std::fabs(double(s.r[i]) - s.r[i - 1])});
    return d;
}

// A switch request issued before block `at` (between blocks).
struct Event {
    std::size_t at;
    std::size_t stage;
    bool on;
};

// ------------------------------------------------------------------ generic chain

// Three gain stages; the last one may be the protection stage.
struct GainChain {
    dsp::GainProcessor a, b, c;
    dsp::AudioProcessorChain chain;
    explicit GainChain(bool protect)
    {
        static_cast<void>(a.set_gain(2.0F));
        static_cast<void>(b.set_gain(0.5F));
        static_cast<void>(c.set_gain(0.25F));
        static_cast<void>(chain.add_stage(a, "a"));
        static_cast<void>(chain.add_stage(b, "b"));
        static_cast<void>(chain.add_stage(c, "c"));
        if (protect)
            static_cast<void>(chain.set_protection_stage(2));
        static_cast<void>(chain.prepare(fs, block));
    }
};

Stereo run_generic(bool protect, const std::vector<Event>& events, const Stereo& in)
{
    GainChain g(protect);
    Stereo out = in;
    for (std::size_t pos = 0, k = 0; pos < out.l.size(); pos += block, ++k) {
        const dsp::RtScope rt;
        for (const Event& e : events)
            if (e.at == k)
                static_cast<void>(g.chain.set_enabled_live(e.stage, e.on));
        g.chain.process(dsp::AudioBlock{out.l.data() + pos, out.r.data() + pos, frames(out, pos), fs});
    }
    return out;
}

void test_single_switching_unchanged()
{
    const Stereo in = program(block * 200);
    GainChain probe(true);
    check(!probe.chain.set_protection_stage(3) && probe.chain.set_protection_stage(dsp::AudioProcessorChain::no_stage)
              && probe.chain.set_protection_stage(2),
          "set_protection_stage: invalid index refused, no_stage and a valid stage accepted");

    // Only one stage changes at a time and never while another is fading.
    const std::vector<std::vector<Event>> cases = {
        {{10, 2, false}},                                     // protection stage off
        {{10, 2, false}, {40, 2, true}},                      // off, later on
        {{10, 2, false}, {11, 2, true}},                      // reversed mid-fade
        {{10, 2, false}, {11, 2, true}, {12, 2, false}},      // reversed twice
        {{10, 0, false}, {40, 2, false}},                     // other stage first, after its fade
        {{10, 1, false}, {12, 1, true}},                      // another stage, reversed
        {{10, 0, false}, {40, 0, true}, {80, 2, false}, {120, 2, true}},
    };
    bool identical = true;
    for (const auto& events : cases) {
        const Stereo plain = run_generic(false, events, in);
        const Stereo guarded = run_generic(true, events, in);
        identical = identical && plain.l == guarded.l && plain.r == guarded.r;
    }
    std::vector<Event> toggles;
    for (std::size_t k = 10; k < 60; ++k)
        toggles.push_back({k, 2, (k % 2) == 1});
    const Stereo plain = run_generic(false, toggles, in);
    const Stereo guarded = run_generic(true, toggles, in);
    identical = identical && plain.l == guarded.l && plain.r == guarded.r;
    check(identical, "single switching (off, on, mid-fade reversals, a toggle every block): bit-identical with and "
                     "without the rule");
}

// ------------------------------------------------------------------ effect chain

control::ChainConfig maxima_v12()
{
    dsp::EffectChain c;
    static_cast<void>(ciayn::backend::apply_preset(c, ciayn::backend::Preset::demo));
    control::ChainConfig cfg = control::ChainConfig::from(c);
    cfg.equalizer.bands = {{60, 12, 1.0}, {3000, 9, 0.7}, {12000, 12, 1.5}};
    cfg.clarity.intensity = 1.0;
    cfg.clarity.presence_boost_db = 6;
    cfg.clarity.detail_boost_db = 4;
    cfg.surround.width = 5.0;
    cfg.surround.depth = 1.0;
    cfg.reverb.wet = 1.0;
    cfg.reverb.dry = 2.0;
    cfg.limiter.output_gain_db = 12;
    cfg.limiter.ceiling_db = -3;
    return cfg;
}

struct Trace {
    Stereo out;
    std::vector<double> limiter_gain;    // per block, after processing
    std::vector<StageState> limiter_state;
    std::vector<bool> other_turning_off; // per block, at the start (after the requests)
    std::vector<bool> deferred;          // per block, after processing
    std::vector<StageState> final_state;
};

Trace run_chain(const control::ChainConfig& base, unsigned initial_mask, const std::vector<Event>& events,
                const Stereo& in)
{
    control::ChainConfig cfg = base;
    for (std::size_t s = 0; s < dsp::effect_stage_count; ++s)
        cfg.enabled[s] = (initial_mask >> s) & 1U;
    auto c = std::make_unique<dsp::EffectChain>();
    static_cast<void>(cfg.store(*c));
    static_cast<void>(c->prepare(fs, block));
    Trace t;
    t.out = in;
    for (std::size_t pos = 0, k = 0; pos < t.out.l.size(); pos += block, ++k) {
        const dsp::RtScope rt;
        for (const Event& e : events)
            if (e.at == k) {
                dsp::LiveUpdate u;
                u.target = dsp::LiveTarget::stage_enable;
                u.v[0] = static_cast<double>(e.stage);
                u.v[1] = e.on ? 1.0 : 0.0;
                c->apply_live(u);
            }
        bool other = false;
        for (std::size_t s = 0; s < dsp::effect_stage_count; ++s)
            other = other || (s != kLimiter && c->chain().stage_state(s) == StageState::turning_off);
        t.other_turning_off.push_back(other);
        c->process(dsp::AudioBlock{t.out.l.data() + pos, t.out.r.data() + pos, frames(t.out, pos), fs});
        t.limiter_gain.push_back(c->chain().switch_gain(kLimiter));
        t.limiter_state.push_back(c->chain().stage_state(kLimiter));
        t.deferred.push_back(c->chain().protection_off_deferred());
    }
    for (std::size_t s = 0; s < dsp::effect_stage_count; ++s)
        t.final_state.push_back(c->chain().stage_state(s));
    return t;
}

// |out| <= max(|L|, |D|) for every sample (exact: a convex combination).
bool bounded(const Trace& t, const Trace& lim_on, const Trace& lim_off)
{
    for (std::size_t i = 0; i < t.out.l.size(); ++i) {
        if (std::fabs(t.out.l[i]) > std::max(std::fabs(lim_on.out.l[i]), std::fabs(lim_off.out.l[i]))
            || std::fabs(t.out.r[i]) > std::max(std::fabs(lim_on.out.r[i]), std::fabs(lim_off.out.r[i])))
            return false;
    }
    return true;
}

// While the limiter is deferred (or fully on), every sample of the block is
// within the ceiling.
bool protected_while_deferred(const Trace& t, double ceiling)
{
    for (std::size_t k = 0; k < t.limiter_gain.size(); ++k) {
        if (t.limiter_gain[k] != 1.0)
            continue;
        for (std::size_t i = k * block; i < std::min<std::size_t>((k + 1) * block, t.out.l.size()); ++i)
            if (std::fabs(t.out.l[i]) > ceiling || std::fabs(t.out.r[i]) > ceiling)
                return false;
    }
    return true;
}

// The limiter's fade never starts (gain below 1) in a block where another
// stage was turning off at the block start, unless it had already started.
bool never_starts_during_other_fade(const Trace& t)
{
    bool started = false;
    for (std::size_t k = 0; k < t.limiter_gain.size(); ++k) {
        if (!started && t.limiter_gain[k] < 1.0) {
            if (t.other_turning_off[k])
                return false;
            started = true;
        }
    }
    return true;
}

void test_simultaneous_off()
{
    const control::ChainConfig cfg = maxima_v12();
    const double ceiling = std::pow(10.0, cfg.limiter.ceiling_db / 20.0) * (1 + 1e-6);
    const Stereo in = program(fs * 2 / block * block);
    const Stereo smooth = tones(fs * 2 / block * block);
    const std::size_t at = fs / 2 / block;   // block index of the switch
    const std::size_t t0 = at * block, win = fs / 10;
    bool kept = true, prot = true, bound = true, order = true, clickfree = true, finals = true, later = true;
    double worst = 0, worst_noisy = 0;
    int worst_mask = -1;
    // Step ratio with the combination matrix's windows: during [t, t + 0.1 s)
    // against the steady state before [t - 0.1 s, t) and after
    // [t + 0.1 s, t + 0.2 s).
    const auto ratio_of = [&](const Stereo& o, double& during, double& steady) {
        steady = std::max(max_step(o, t0 - win, t0), max_step(o, t0 + win, t0 + 2 * win));
        during = max_step(o, t0, t0 + win);
        return steady > 0 ? during / steady : 0.0;
    };
    for (unsigned subset = 1; subset < 16; ++subset) {   // other stages switched off with the limiter
        std::vector<Event> first{{at, kLimiter, false}}, last, others;
        for (std::size_t s = 0; s < 4; ++s)
            if ((subset >> s) & 1U) {
                first.push_back({at, s, false});
                last.push_back({at, s, false});
                others.push_back({at, s, false});
            }
        last.push_back({at, kLimiter, false});
        const Trace a = run_chain(cfg, 31, first, in);
        const Trace b = run_chain(cfg, 31, last, in);
        const Trace lim_on = run_chain(cfg, 31, others, in);        // limiter kept on
        const Trace lim_off = run_chain(cfg, 15, others, in);       // limiter off from the start
        order = order && a.out.l == b.out.l && a.out.r == b.out.r;
        // Limiter gain exactly 1 while any other stage is turning off.
        for (std::size_t k = 0; k < a.limiter_gain.size(); ++k)
            if (a.other_turning_off[k])
                kept = kept && a.limiter_gain[k] == 1.0 && a.limiter_state[k] == StageState::turning_off;
        // The fade does happen afterwards: 20 ms, ending off.
        std::size_t start = 0;
        while (start < a.limiter_gain.size() && a.limiter_gain[start] == 1.0)
            ++start;
        later = later && start > at && start < a.limiter_gain.size() && !a.other_turning_off[start];
        finals = finals && a.final_state[kLimiter] == StageState::off;
        for (std::size_t s = 0; s < 4; ++s)
            finals = finals && a.final_state[s] == (((subset >> s) & 1U) ? StageState::off : StageState::on);
        prot = prot && protected_while_deferred(a, ceiling);
        bound = bound && bounded(a, lim_on, lim_off);
        // Click-free: the matrix criterion on the matrix's smooth signal.
        const Trace sm = run_chain(cfg, 31, first, smooth);
        double during = 0, steady = 0;
        const double ratio = ratio_of(sm.out, during, steady);
        if (ratio > worst) {
            worst = ratio;
            worst_mask = static_cast<int>(subset);
        }
        clickfree = clickfree && during <= 1.5 * steady + 1e-6;
        double nd = 0, ns = 0;
        worst_noisy = std::max(worst_noisy, ratio_of(a.out, nd, ns));
    }
    std::printf("[INFO] simultaneous off at the 1.2 maxima, 15 subsets: worst step ratio %.3f (subset 0x%x) on the "
                "matrix's smooth signal\n", worst, worst_mask);
    std::printf("[INFO] with broadband noise added (not a click criterion): worst ratio %.3f. Once the limiter is off, "
                "a reverb that stays on exposes its tail of the earlier hot signal; every sample stays within "
                "max(|limiter on|, |limiter off|)\n", worst_noisy);
    check(kept, "simultaneous off: the limiter gain stays exactly 1 (state turning_off) while another effect is "
                "turning off (15 subsets)");
    check(later, "simultaneous off: the limiter then fades out, starting in a block where nothing else turns off");
    check(prot, "simultaneous off: |out| <= ceiling for every sample while the limiter is held");
    check(bound, "simultaneous off: every sample within max(|limiter on|, |limiter off|) (the switch adds no level of its own)");
    check(clickfree, "simultaneous off: click-free (matrix criterion: max step <= 1.5 x steady, 15 subsets)");
    check(order, "simultaneous off: the limiter request first or last renders bit-identically");
    check(finals, "simultaneous off: final states are the requested ones");
}

void test_single_limiter_like_any_stage()
{
    const control::ChainConfig cfg = maxima_v12();
    const Stereo in = program(fs);
    const Trace lim = run_chain(cfg, 31, {{20, kLimiter, false}}, in);
    const Trace rev = run_chain(cfg, 31, {{20, static_cast<std::size_t>(EffectStage::reverb), false}}, in);
    // The reverb's gain trajectory (index 3) through the same accessor.
    auto c = std::make_unique<dsp::EffectChain>();
    control::ChainConfig k = cfg;
    static_cast<void>(k.store(*c));
    static_cast<void>(c->prepare(fs, block));
    std::vector<double> reverb_gain;
    Stereo out = in;
    for (std::size_t pos = 0, b = 0; pos < out.l.size(); pos += block, ++b) {
        const dsp::RtScope rt;
        if (b == 20) {
            dsp::LiveUpdate u;
            u.target = dsp::LiveTarget::stage_enable;
            u.v[0] = static_cast<double>(EffectStage::reverb);
            u.v[1] = 0.0;
            c->apply_live(u);
        }
        c->process(dsp::AudioBlock{out.l.data() + pos, out.r.data() + pos, frames(out, pos), fs});
        reverb_gain.push_back(c->chain().switch_gain(static_cast<std::size_t>(EffectStage::reverb)));
    }
    check(lim.limiter_gain == reverb_gain && lim.limiter_gain[20] < 1.0 && lim.final_state[kLimiter] == StageState::off,
          "limiter alone: its fade starts in the next block and follows exactly the same 20 ms curve as any stage");
    check(!rev.deferred[20] && !lim.deferred[20], "limiter alone: never reported as deferred");
}

void test_rapid_reversals()
{
    const control::ChainConfig cfg = maxima_v12();
    const double ceiling = std::pow(10.0, cfg.limiter.ceiling_db / 20.0) * (1 + 1e-6);
    const Stereo in = program(fs * 2 / block * block);
    const std::size_t sur = static_cast<std::size_t>(EffectStage::surround);
    const std::size_t rev = static_cast<std::size_t>(EffectStage::reverb);

    // (a) limiter back on while deferred: never leaves gain 1.
    const Trace a = run_chain(cfg, 31, {{40, kLimiter, false}, {40, sur, false}, {40, rev, false}, {41, kLimiter, true}}, in);
    const bool always_one = std::all_of(a.limiter_gain.begin(), a.limiter_gain.end(), [](double g) { return g == 1.0; });
    check(always_one && a.final_state[kLimiter] == StageState::on && !a.deferred.back()
              && protected_while_deferred(a, ceiling),
          "reversal: limiter back on while deferred: gain stays exactly 1, back to on, |out| <= ceiling throughout");

    // (b) another effect switched back on mid-fade releases the limiter.
    const std::vector<Event> b_events{{40, kLimiter, false}, {40, sur, false}, {41, sur, true}};
    const Trace b = run_chain(cfg, 31, b_events, in);
    const Trace b_on = run_chain(cfg, 31, {{40, sur, false}, {41, sur, true}}, in);
    const Trace b_off = run_chain(cfg, 15, {{40, sur, false}, {41, sur, true}}, in);
    check(never_starts_during_other_fade(b) && b.final_state[kLimiter] == StageState::off
              && b.final_state[sur] == StageState::on && bounded(b, b_on, b_off) && protected_while_deferred(b, ceiling),
          "reversal: surround back on mid-fade: the limiter fades once nothing turns off; bounded; final states as requested");

    // (c) reverb toggled every block while the limiter waits, then off.
    std::vector<Event> c_events{{40, kLimiter, false}};
    std::vector<Event> c_others;
    for (std::size_t k = 40; k < 60; ++k) {
        c_events.push_back({k, rev, (k % 2) == 1});
        c_others.push_back({k, rev, (k % 2) == 1});
    }
    c_events.push_back({60, rev, false});
    c_others.push_back({60, rev, false});
    const Trace c = run_chain(cfg, 31, c_events, in);
    const Trace c_on = run_chain(cfg, 31, c_others, in);
    const Trace c_off = run_chain(cfg, 15, c_others, in);
    check(never_starts_during_other_fade(c) && c.final_state[kLimiter] == StageState::off
              && c.final_state[rev] == StageState::off && bounded(c, c_on, c_off) && protected_while_deferred(c, ceiling),
          "reversal: reverb toggled every block: the limiter fade never starts while reverb turns off; bounded; ends off");

    // (d) the limiter toggled off/on/off with others fading: ends off, bounded.
    const std::vector<Event> d_events{{40, kLimiter, false}, {40, sur, false}, {41, kLimiter, true}, {42, kLimiter, false}};
    const Trace d = run_chain(cfg, 31, d_events, in);
    const Trace d_on = run_chain(cfg, 31, {{40, sur, false}}, in);
    const Trace d_off = run_chain(cfg, 15, {{40, sur, false}}, in);
    check(never_starts_during_other_fade(d) && d.final_state[kLimiter] == StageState::off && bounded(d, d_on, d_off)
              && protected_while_deferred(d, ceiling),
          "reversal: limiter off/on/off while surround fades: never starts early; bounded; ends off");

    bool finite = true;
    for (const Trace* t : {&a, &b, &c, &d})
        for (std::size_t i = 0; i < t->out.l.size(); ++i)
            finite = finite && std::isfinite(t->out.l[i]) && std::isfinite(t->out.r[i]);
    check(finite, "reversals: every sample finite");
}

} // namespace

int main()
{
    test_single_switching_unchanged();
    test_single_limiter_like_any_stage();
    test_simultaneous_off();
    test_rapid_reversals();
    return ciayn::test::finish("protection stage switching");
}
