// SPDX-License-Identifier: GPL-3.0-or-later
// Per-processor live updates (M15): ramps land exactly on their targets,
// steady state equals a freshly prepared processor, transitions stay below
// the click metric, no stale reverb tail, limiter never exceeds the
// instantaneous ceiling, FIR crossfade and slot state machine, no-op
// updates are bit-exact, and the audio-side code allocates/locks nothing.

#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/fir_design.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include "rt_guard.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <numbers>
#include <span>
#include <vector>

namespace {

using namespace ciayn::dsp;
using ciayn::test::check;

constexpr std::uint32_t fs = 48000;
constexpr std::uint32_t block = 256;

struct Stereo {
    std::vector<float> l;
    std::vector<float> r;
};

// Two-tone stereo signal with content in the clarity/surround bands.
Stereo tones(std::size_t n, float amp = 0.25F)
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

// Runs `p` over the signal in blocks; at sample `at` (block aligned) the
// update is applied (inside an RtScope, like the audio thread).
template <typename P>
Stereo run(P& p, const Stereo& in, std::size_t at = SIZE_MAX, const LiveUpdate* u = nullptr)
{
    Stereo out = in;
    for (std::size_t off = 0; off < in.l.size(); off += block) {
        const RtScope rt;
        if (u != nullptr && off == at)
            p.apply_live(*u);
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(block, in.l.size() - off));
        p.process(AudioBlock{out.l.data() + off, out.r.data() + off, n, fs});
    }
    return out;
}

double max_d2(const std::vector<float>& x, std::size_t lo, std::size_t hi)
{
    double m = 0.0;
    for (std::size_t i = std::max<std::size_t>(lo, 2); i < std::min(hi, x.size()); ++i)
        m = std::max(m, std::fabs(double(x[i]) - 2.0 * double(x[i - 1]) + double(x[i - 2])));
    return m;
}

// Click metric: in +-10 ms around the change, the peak second difference of
// the transition output must not exceed 1.5x the larger of the two steady
// states (old settings / new settings) over the same window.
bool click_ok(const Stereo& moving, const Stereo& before, const Stereo& after, std::size_t at,
              const char* what)
{
    const std::size_t w = fs / 100;
    const std::size_t lo = at > w ? at - w : 0;
    const std::size_t hi = at + w + fs / 10;   // covers the longest (100 ms) ramp
    double worst = 0.0;
    for (int ch = 0; ch < 2; ++ch) {
        const auto& m = ch ? moving.r : moving.l;
        const auto& b = ch ? before.r : before.l;
        const auto& a = ch ? after.r : after.l;
        const double ref = std::max(max_d2(b, lo, hi), max_d2(a, lo, hi));
        const double got = max_d2(m, lo, hi);
        worst = std::max(worst, ref > 0 ? got / ref : (got > 1e-9 ? 1e9 : 0.0));
    }
    std::cout << "    click metric " << what << ": " << worst << "x\n";
    return worst <= 1.5;
}

// Steady-state surround output for an arbitrary coefficient set (the
// v1 algorithm), used to build the path envelope of a depth ramp.
Stereo surround_steady(const Stereo& in, double width,
                       const std::array<double, DifferentialSurround::section_count>& c)
{
    Stereo out = in;
    std::array<double, DifferentialSurround::section_count> st{};
    for (std::size_t i = 0; i < in.l.size(); ++i) {
        const double mid = 0.5 * (double(in.l[i]) + double(in.r[i]));
        double side = 0.5 * (double(in.l[i]) - double(in.r[i]));
        for (std::size_t k = 0; k < c.size(); ++k) {
            const double y = c[k] * side + st[k];
            st[k] = side - c[k] * y;
            side = y;
        }
        side *= width;
        out.l[i] = static_cast<float>(mid + side);
        out.r[i] = static_cast<float>(mid - side);
    }
    return out;
}

// Click metric against an envelope of steady states. For effects that
// change the phase between mid and side (surround depth), intermediate
// settings legitimately have higher sample-to-sample peaks than either end
// point (the two components interfere differently), so the reference is
// the maximum over steady states sampled along the actual interpolation
// path, not just the two end points.
bool click_ok_path(const Stereo& moving, const std::vector<Stereo>& path, std::size_t at,
                   const char* what)
{
    const std::size_t w = fs / 100;
    const std::size_t lo = at > w ? at - w : 0;
    const std::size_t hi = at + w + fs / 10;
    double worst = 0.0;
    for (int ch = 0; ch < 2; ++ch) {
        double ref = 0.0;
        for (const Stereo& st : path) {
            const auto& x = ch ? st.r : st.l;
            // Steady part only (skip each reference's own start-up).
            ref = std::max(ref, max_d2(x, x.size() / 2, x.size()));
        }
        const double got = max_d2(ch ? moving.r : moving.l, lo, hi);
        worst = std::max(worst, got / ref);
    }
    std::cout << "    click metric " << what << " (vs. path envelope): " << worst << "x\n";
    return worst <= 1.5;
}

LiveUpdate make(LiveTarget t, std::initializer_list<double> v)
{
    LiveUpdate u;
    u.target = t;
    std::size_t i = 0;
    for (const double x : v)
        u.v[i++] = x;
    return u;
}

bool same(const Stereo& a, const Stereo& b, std::size_t from = 0)
{
    for (std::size_t i = from; i < a.l.size(); ++i)
        if (a.l[i] != b.l[i] || a.r[i] != b.r[i])
            return false;
    return true;
}

// ---------------------------------------------------------------------

void limiter()
{
    const std::size_t n = fs;   // 1 s
    Stereo loud = tones(n, 0.6F);
    MasterLimiterConfig c0;
    c0.ceiling_db = -1.0;
    MasterLimiter lim(c0);
    static_cast<void>(lim.prepare(fs, block));

    const std::size_t at = 12 * block;
    const double c_new = MasterLimiter::ceiling_linear_for(-6.0);
    const LiveUpdate u = make(LiveTarget::limiter_ceiling, {c_new});
    const Stereo out = run(lim, loud, at, &u);

    // Instantaneous ceiling schedule.
    const double c_old = MasterLimiter::ceiling_linear_for(-1.0);
    const std::uint32_t frames = ramp_frames(limiter_ceiling_ramp_ms, fs);
    bool under = true;
    for (std::size_t i = 0; i < n; ++i) {
        double c = c_old;
        if (i >= at)
            c = i - at + 1 >= frames ? c_new : c_old + (c_new - c_old) * double(i - at + 1) / frames;
        under = under && std::fabs(double(out.l[i])) <= c * (1 + 1e-6) && std::fabs(double(out.r[i])) <= c * (1 + 1e-6);
    }
    check(under, "limiter: output never exceeds the instantaneous (ramped) ceiling");

    MasterLimiterConfig c1 = c0;
    c1.ceiling_db = -6.0;
    MasterLimiter fresh(c1);
    static_cast<void>(fresh.prepare(fs, block));
    check(lim.ceiling_linear() == fresh.ceiling_linear() && !lim.ceiling_ramping(),
          "limiter: ceiling lands exactly on the freshly prepared value after 50 ms");
    double peak = 0;
    for (std::size_t i = at + frames + 1024; i < n; ++i)
        peak = std::max(peak, double(std::fabs(out.l[i])));
    check(peak <= c_new * (1 + 1e-6) && peak > c_new * 0.9, "limiter: peaks settle at the new ceiling");

    MasterLimiter a(c0);
    static_cast<void>(a.prepare(fs, block));
    const LiveUpdate rel = make(LiveTarget::limiter_release, {MasterLimiter::release_alpha_for(400.0, fs)});
    { const RtScope rt; a.apply_live(rel); }
    MasterLimiterConfig c2 = c0;
    c2.release_ms = 400.0;
    MasterLimiter fresh2(c2);
    static_cast<void>(fresh2.prepare(fs, block));
    check(a.release_coefficient() == fresh2.release_coefficient(),
          "limiter: live release coefficient equals the prepared one");
}

void surround()
{
    const std::size_t n = fs / 2;
    const Stereo in = tones(n);
    const std::size_t at = 20 * block;

    for (const auto& [w0, w1] : {std::pair{1.0, 1.6}, std::pair{1.6, 0.4}}) {
        DifferentialSurroundConfig a{w0, 0.0};
        DifferentialSurroundConfig b{w1, 0.0};
        DifferentialSurround s(a), sa(a), sb(b);
        for (auto* p : {&s, &sa, &sb})
            static_cast<void>(p->prepare(fs, block));
        const LiveUpdate u = make(LiveTarget::surround_width, {w1});
        const Stereo moving = run(s, in, at, &u);
        const Stereo before = run(sa, in);
        const Stereo after = run(sb, in);
        check(click_ok(moving, before, after, at, "surround width"), "surround: width change is click-free");
        const std::size_t settle = at + ramp_frames(surround_width_ramp_ms, fs) + block;
        check(same(moving, after, settle), "surround: after the 20 ms ramp the output equals a "
                                           "freshly prepared processor (width only, bit-exact)");
        check(s.is_bypassed() == sb.is_bypassed(), "surround: bypass flag re-evaluated after the ramp");
    }

    for (const auto& [d0, d1] : {std::pair{0.0, 0.8}, std::pair{0.8, 0.3}, std::pair{0.6, 0.0}}) {
        DifferentialSurroundConfig a{1.2, d0};
        DifferentialSurroundConfig b{1.2, d1};
        DifferentialSurround s(a), sa(a), sb(b);
        for (auto* p : {&s, &sa, &sb})
            static_cast<void>(p->prepare(fs, block));
        LiveUpdate u = make(LiveTarget::surround_depth, {d1});
        std::array<double, DifferentialSurround::section_count> co{};
        std::array<double, DifferentialSurround::section_count> hz{};
        DifferentialSurround::coefficients_for(d1, fs, co, hz);
        for (std::size_t k = 0; k < co.size(); ++k)
            u.v[1 + k] = co[k];
        const Stereo moving = run(s, in, at, &u);
        // Path: the linear coefficient interpolation actually used.
        std::array<double, DifferentialSurround::section_count> c0{};
        DifferentialSurround::coefficients_for(d0, fs, c0, hz);
        std::vector<Stereo> path;
        for (int step = 0; step <= 40; ++step) {
            std::array<double, DifferentialSurround::section_count> c{};
            for (std::size_t k = 0; k < c.size(); ++k)
                c[k] = c0[k] + (co[k] - c0[k]) * step / 40.0;
            path.push_back(surround_steady(in, 1.2, c));
        }
        static_cast<void>(sa);
        check(click_ok_path(moving, path, at, "surround depth"), "surround: depth change is click-free");
        check(s.coefficients() == sb.coefficients() && s.allpass_active() == sb.allpass_active()
                  && !s.ramping(),
              "surround: depth coefficients land exactly on the prepared set after 50 ms");
    }

    DifferentialSurround s(DifferentialSurroundConfig{1.0, 0.0});
    static_cast<void>(s.prepare(fs, block));
    const Stereo in2 = tones(fs / 4);
    LiveUpdate w = make(LiveTarget::surround_width, {1.5});
    run(s, in2, 0, &w);
    w.v[0] = 1.0;
    run(s, in2, 0, &w);
    check(s.is_bypassed(), "surround: back to width 1 / depth 0 restores the exact bypass");
}

void clarity()
{
    const std::size_t n = fs / 2;
    const Stereo in = tones(n);
    const std::size_t at = 40 * block;

    ClarityConfig off;   // intensity 0: bypass
    ClarityConfig on = off;
    on.intensity = 0.8;
    on.presence_boost_db = 5.0;
    for (const auto& [a, b] : {std::pair{off, on}, std::pair{on, off}}) {
        ClarityEnhancer c(a), ca(a), cb(b);
        for (auto* p : {&c, &ca, &cb})
            static_cast<void>(p->prepare(fs, block));
        const LiveUpdate u = make(LiveTarget::clarity_boosts,
                                  {ClarityEnhancer::boost_max_for(b.intensity, b.presence_boost_db),
                                   ClarityEnhancer::boost_max_for(b.intensity, b.detail_boost_db)});
        const Stereo moving = run(c, in, at, &u);
        const Stereo before = run(ca, in);
        const Stereo after = run(cb, in);
        check(click_ok(moving, before, after, at, a.intensity == 0 ? "clarity on" : "clarity off"),
              "clarity: intensity change is click-free");
        check(c.is_bypassed() == cb.is_bypassed() && !c.ramping(),
              "clarity: bypass entered/left consistently with a prepared processor");
        check(c.presence_max_target() == ClarityEnhancer::boost_max_for(b.intensity, b.presence_boost_db),
              "clarity: boost lands exactly on its target");
    }

    ClarityEnhancer c(on);
    static_cast<void>(c.prepare(fs, block));
    ClarityConfig d = on;
    d.masking_sensitivity = 0.9;
    d.attack_ms = 30;
    d.release_ms = 500;
    const LiveUpdate u = make(LiveTarget::clarity_detector,
                              {ClarityEnhancer::threshold_for(0.9), ClarityEnhancer::time_coef_for(30, fs),
                               ClarityEnhancer::time_coef_for(500, fs)});
    { const RtScope rt; c.apply_live(u); }
    ClarityEnhancer fresh(d);
    static_cast<void>(fresh.prepare(fs, block));
    check(c.threshold_db() == fresh.threshold_db(), "clarity: live detector threshold equals the prepared one");
}

void reverb()
{
    const std::size_t n = fs;
    const Stereo in = tones(n, 0.2F);
    ReverbConfig wet;
    wet.wet = 0.3;
    wet.decay_time_seconds = 1.5;
    ReverbConfig dry = wet;
    dry.wet = 0.0;

    // Wet ramp while playing.
    {
        StereoReverb r(dry), ra(dry), rb(wet);
        for (auto* p : {&r, &ra, &rb})
            static_cast<void>(p->prepare(fs, block));
        const std::size_t at = 40 * block;
        const LiveUpdate u = make(LiveTarget::reverb_mix, {0.3, 1.0, 1.0});
        const Stereo moving = run(r, in, at, &u);
        const Stereo before = run(ra, in);
        // "after" reference: wet reverb from the start (steady state), which
        // has at least the transition's high-frequency content.
        const Stereo after = run(rb, in);
        check(click_ok(moving, before, after, at, "reverb wet"), "reverb: wet change is click-free");
        check(!r.is_dry_only() && !r.ramping() && r.wet_target() == 0.3, "reverb: wet ramp reaches its target");
    }

    // Frozen tail: no stale reverb after re-arming.
    {
        StereoReverb r(wet);
        static_cast<void>(r.prepare(fs, block));
        Stereo burst = tones(fs / 2, 0.5F);
        run(r, burst);                             // fills the FDN
        LiveUpdate u = make(LiveTarget::reverb_mix, {0.0, 1.0, 1.0});
        Stereo silence{std::vector<float>(fs / 2, 0.0F), std::vector<float>(fs / 2, 0.0F)};
        run(r, silence, 0, &u);                    // wet -> 0: tail frozen
        check(r.is_dry_only(), "reverb: wet 0 enters dry-only mode (tail frozen)");
        u.v[0] = 0.3;
        const Stereo rearm = run(r, silence, 0, &u);
        double energy = 0;
        for (std::size_t i = 0; i < rearm.l.size(); ++i)
            energy += double(rearm.l[i]) * double(rearm.l[i]) + double(rearm.r[i]) * double(rearm.r[i]);
        check(energy == 0.0 && !r.is_dry_only() && !r.is_clearing(),
              "reverb: re-arming clears the frozen tail (silence in -> exactly silence out)");

        // After the clear, an impulse gives exactly the response of a fresh reverb.
        StereoReverb fresh(wet);
        static_cast<void>(fresh.prepare(fs, block));
        // Both have processed the same number of frames since their state was zeroed?
        // fresh: 0 frames; r: frames since the clear finished. Align by
        // comparing tails' energy instead of samples.
        Stereo imp{std::vector<float>(fs, 0.0F), std::vector<float>(fs, 0.0F)};
        imp.l[0] = 1.0F;
        imp.r[0] = 1.0F;
        const Stereo y1 = run(r, imp);
        const Stereo y2 = run(fresh, imp);
        double e1 = 0, e2 = 0;
        for (std::size_t i = 0; i < y1.l.size(); ++i) {
            e1 += double(y1.l[i]) * double(y1.l[i]);
            e2 += double(y2.l[i]) * double(y2.l[i]);
        }
        check(std::fabs(e1 - e2) / e2 < 1e-3, "reverb: impulse response after re-arming matches a fresh reverb");
    }

    // Decay / damping interpolation lands on the prepared coefficients.
    {
        StereoReverb r(wet);
        static_cast<void>(r.prepare(fs, block));
        ReverbConfig w2 = wet;
        w2.decay_time_seconds = 4.0;
        w2.damping_frequency_hz = 3000.0;
        std::array<double, StereoReverb::line_count> g{}, a{};
        StereoReverb::feedback_for(r.delay_lengths(), 4.0, 3000.0, fs, g, a);
        LiveUpdate u = make(LiveTarget::reverb_decay, {});
        for (std::size_t i = 0; i < g.size(); ++i) {
            u.v[i] = g[i];
            u.v[g.size() + i] = a[i];
        }
        StereoReverb rb(w2), ra(wet);
        static_cast<void>(rb.prepare(fs, block));
        static_cast<void>(ra.prepare(fs, block));
        const std::size_t at = 40 * block;
        const Stereo moving = run(r, in, at, &u);
        const Stereo before = run(ra, in);
        const Stereo after = run(rb, in);
        check(click_ok(moving, before, after, at, "reverb decay"), "reverb: decay/damping change is click-free");
        check(r.feedback_gains() == rb.feedback_gains() && r.damping_coefficients() == rb.damping_coefficients()
                  && !r.ramping(),
              "reverb: feedback gains and damping land exactly on the prepared values after 100 ms");
        bool stable = true;
        for (const double x : r.feedback_gains())
            stable = stable && x < 1.0;
        check(stable, "reverb: all feedback gains stay below 1");
    }

    // Dry-only bypass round trip.
    {
        StereoReverb r(dry);
        static_cast<void>(r.prepare(fs, block));
        check(r.is_bypassed(), "reverb: wet 0 / dry 1 is the exact bypass");
        LiveUpdate u = make(LiveTarget::reverb_mix, {0.0, 0.5, 1.0});
        run(r, in, 0, &u);
        check(!r.is_bypassed(), "reverb: dry 0.5 leaves the bypass");
        u.v[1] = 1.0;
        run(r, in, 0, &u);
        check(r.is_bypassed(), "reverb: dry back to 1 returns to the exact bypass");
    }
}

void equalizer()
{
    FirEqualizerConfig flat;
    FirEqualizerConfig boost = flat;
    boost.bands = {{1000.0, 6.0, 1.0}};
    FirEqualizer eq(flat), fresh(boost);
    static_cast<void>(eq.prepare(fs, block));
    static_cast<void>(fresh.prepare(fs, block));

    std::vector<float> h;
    check(design_fir_equalizer(boost, fs, h) == FirEqError::none, "fir: worker-style design succeeds");
    const int s = eq.find_free_slot();
    check(s == 1 && eq.slot_state(0) == FirEqualizer::SlotState::active, "fir: slot 0 active, slot 1 free");
    check(eq.fill_slot(s, h, boost) && eq.slot_state(s) == FirEqualizer::SlotState::ready,
          "fir: FREE -> READY");
    check(!eq.fill_slot(s, h, boost) && eq.illegal_writes() == 1,
          "fir: writing a READY slot is refused and counted");
    check(!eq.fill_slot(0, h, boost) && eq.illegal_writes() == 2,
          "fir: writing the ACTIVE slot is refused and counted");
    check(eq.can_publish(), "fir: can publish while nothing is in flight");
    const std::uint32_t gen = eq.publish_slot(s);
    check(!eq.can_publish(), "fir: only one publication at a time");

    LiveUpdate bad = make(LiveTarget::eq_switch, {double(s), double(gen + 7)});
    { const RtScope rt; eq.apply_live(bad); }
    check(eq.rejected_switches() == 1 && eq.active_slot() == 0, "fir: switch with a wrong generation is refused");

    const Stereo in = tones(fs / 2);
    const LiveUpdate u = make(LiveTarget::eq_switch, {double(s), double(gen)});
    const std::size_t at = 20 * block;
    const Stereo moving = run(eq, in, at, &u);
    const Stereo after = run(fresh, in);
    FirEqualizer flat_ref(flat);
    static_cast<void>(flat_ref.prepare(fs, block));
    const Stereo before = run(flat_ref, in);
    check(click_ok(moving, before, after, at, "fir crossfade"), "fir: coefficient exchange is click-free");
    check(eq.slot_state(0) == FirEqualizer::SlotState::retired && eq.active_slot() == s,
          "fir: after the 20 ms crossfade the old slot is RETIRED and the new one ACTIVE");
    const std::size_t settle = at + ramp_frames(eq_crossfade_ms, fs) + block;
    check(same(moving, after, settle), "fir: after the crossfade the output is bit-identical to a "
                                       "freshly prepared equalizer");
    const ResponseReport r1 = eq.measure_response();
    const ResponseReport r2 = fresh.measure_response();
    double worst = 0;
    for (std::size_t i = 0; i < r1.points.size(); ++i)
        worst = std::max(worst, std::fabs(r1.points[i].realised_db - r2.points[i].realised_db));
    check(worst <= 0.05, "fir: realised response within 0.05 dB of the prepared design");

    check(eq.find_free_slot() == 0 && eq.slot_state(0) == FirEqualizer::SlotState::free,
          "fir: RETIRED slot is reclaimed as FREE by the control side");
}

void noop_bit_exact()
{
    EffectChain a, b;
    ReverbConfig rc;
    rc.wet = 0.2;
    for (EffectChain* c : {&a, &b}) {
        static_cast<void>(c->reverb().set_config(rc));
        static_cast<void>(c->prepare(fs, block));
    }
    const Stereo in = tones(fs / 4);
    Stereo oa = in, ob = in;
    for (std::size_t off = 0; off < in.l.size(); off += block) {
        const RtScope rt;
        if (off == 10 * block) {
            // Updates to the values the chain already has: no ramp, no change.
            b.apply_live(make(LiveTarget::limiter_ceiling, {MasterLimiter::ceiling_linear_for(-1.0)}));
            b.apply_live(make(LiveTarget::surround_width, {1.0}));
            b.apply_live(make(LiveTarget::reverb_mix, {0.2, 1.0, 1.0}));
        }
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(block, in.l.size() - off));
        a.process(AudioBlock{oa.l.data() + off, oa.r.data() + off, n, fs});
        b.process(AudioBlock{ob.l.data() + off, ob.r.data() + off, n, fs});
    }
    check(same(oa, ob), "chain: updates to the current values leave the output bit-identical");
}

void rt_clean()
{
    if (!ciayn::test::rt_guard_active()) {
        std::cout << "  (RT guard disabled under sanitizers)\n";
        return;
    }
    // Self-test: the guard really sees an allocation and a lock in RT context.
    {
        std::mutex m;
        const RtScope rt;
        int* volatile p = new int(1);
        delete p;
        m.lock();
        m.unlock();
    }
    check(ciayn::test::rt_allocations == 1 && ciayn::test::rt_deallocations == 1
              && ciayn::test::rt_lock_calls == 1,
          "RT guard self-test: counts an allocation, a free and a mutex lock inside RtScope");
    ciayn::test::rt_allocations = 0;
    ciayn::test::rt_deallocations = 0;
    ciayn::test::rt_lock_calls = 0;
    // Exercise every update type on a demo-like chain inside RtScope.
    EffectChain c;
    ReverbConfig rc;
    rc.wet = 0.0;
    static_cast<void>(c.reverb().set_config(rc));
    static_cast<void>(c.prepare(fs, block));
    std::vector<float> h;
    FirEqualizerConfig e;
    e.bands = {{200.0, -3.0, 2.0}};
    static_cast<void>(design_fir_equalizer(e, fs, h));
    const int s = c.equalizer().find_free_slot();
    static_cast<void>(c.equalizer().fill_slot(s, h, e));
    const std::uint32_t gen = c.equalizer().publish_slot(s);

    std::array<double, DifferentialSurround::section_count> co{}, hz{};
    DifferentialSurround::coefficients_for(0.7, fs, co, hz);
    LiveUpdate depth = make(LiveTarget::surround_depth, {0.7});
    for (std::size_t k = 0; k < co.size(); ++k)
        depth.v[1 + k] = co[k];
    std::array<double, StereoReverb::line_count> g{}, a{};
    StereoReverb::feedback_for(c.reverb().delay_lengths(), 3.0, 4000.0, fs, g, a);
    LiveUpdate decay = make(LiveTarget::reverb_decay, {});
    for (std::size_t i = 0; i < g.size(); ++i) {
        decay.v[i] = g[i];
        decay.v[g.size() + i] = a[i];
    }

    Stereo in = tones(fs);
    for (std::size_t off = 0; off < in.l.size(); off += block) {
        const RtScope rt;
        if (off == 4 * block) {
            c.apply_live(make(LiveTarget::limiter_ceiling, {0.5}));
            c.apply_live(make(LiveTarget::limiter_release, {0.999}));
            c.apply_live(make(LiveTarget::surround_width, {1.4}));
            c.apply_live(depth);
            c.apply_live(make(LiveTarget::clarity_boosts, {0.5, 0.3}));
            c.apply_live(make(LiveTarget::clarity_detector, {0.0, 0.01, 0.001}));
            c.apply_live(make(LiveTarget::reverb_mix, {0.3, 0.9, 1.2}));   // triggers the chunked clear
            c.apply_live(decay);
            c.apply_live(make(LiveTarget::eq_switch, {double(s), double(gen)}));
        }
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(block, in.l.size() - off));
        c.process(AudioBlock{in.l.data() + off, in.r.data() + off, n, fs});
    }
    check(ciayn::test::rt_violations() == 0,
          "RT context: 0 allocations, 0 frees, 0 mutex/condvar calls through every live update, "
          "ramp, chunked clear and crossfade");
}

} // namespace

int main()
{
    limiter();
    surround();
    clarity();
    reverb();
    equalizer();
    noop_bit_exact();
    rt_clean();
    return ciayn::test::finish("live update");
}
