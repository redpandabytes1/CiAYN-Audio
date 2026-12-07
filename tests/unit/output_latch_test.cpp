// SPDX-License-Identifier: GPL-3.0-or-later
// Output latch of the StereoBridge (M19): readiness R4. Deterministic, no
// PipeWire, no threads; RT allocations and locks are counted (rt_guard).

#include <ciayn/backend/stereo_bridge.hpp>

#include "rt_guard.hpp"
#include "test_check.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using ciayn::backend::CallbackStatus;
using ciayn::backend::PortBuffer;
using ciayn::backend::ServiceResult;
using ciayn::backend::StereoBridge;
using ciayn::test::check;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kN = 1024;   // > chain latency (751 at neutral), so every passing cycle is audible

struct Cycle {
    std::vector<float> in_l = std::vector<float>(kN, 0.5F);
    std::vector<float> in_r = std::vector<float>(kN, -0.25F);
    std::vector<float> out_l = std::vector<float>(kN, 99.0F);
    std::vector<float> out_r = std::vector<float>(kN, 99.0F);

    CallbackStatus run(StereoBridge& b, std::uint32_t rate = kRate)
    {
        out_l.assign(kN, 99.0F);
        out_r.assign(kN, 99.0F);
        return b.process({in_l.data(), kN}, {in_r.data(), kN}, {out_l.data(), kN}, {out_r.data(), kN}, kN, 1,
                         rate);
    }
    bool silent() const
    {
        for (std::uint32_t i = 0; i < kN; ++i)
            if (out_l[i] != 0.0F || out_r[i] != 0.0F)
                return false;
        return true;
    }
    bool audible() const
    {
        for (std::uint32_t i = 0; i < kN; ++i)
            if (out_l[i] != 0.0F || out_r[i] != 0.0F)
                return std::isfinite(out_l[i]) && std::isfinite(out_r[i]);
        return false;
    }
};

// A bridge prepared at kRate with the latch engaged (as smart mode does).
void prepare(StereoBridge& b, Cycle& c)
{
    b.engage_output_latch();
    static_cast<void>(c.run(b));   // observes the rate
    static_cast<void>(b.service());
}

// Runs cycles until audio passes; returns the number of muted processed cycles.
int cycles_until_open(StereoBridge& b, Cycle& c, int limit = 10)
{
    for (int i = 0; i < limit; ++i) {
        if (c.run(b) == CallbackStatus::processed && c.audible())
            return i;
    }
    return -1;
}


// ---- M20: R4 hold ----------------------------------------------------------

// Deterministic noise without exact zeros; cycle k of a stream.
std::vector<float> noise(std::uint32_t k, std::uint32_t n, std::uint32_t ch)
{
    std::vector<float> v(n);
    std::uint32_t x = 2654435761U * (k + 1) + 40503U * (ch + 1);
    for (auto& s : v) {
        x = x * 1664525U + 1013904223U;
        s = (static_cast<float>(x >> 8) / 16777216.0F - 0.5F) * 0.5F;
        if (s == 0.0F)
            s = 1e-6F;
    }
    return v;
}

struct Out {
    std::vector<float> l, r;
    CallbackStatus st{};
};

// One cycle of n frames; `silent_in` feeds zeros.
Out cycle(StereoBridge& b, std::uint32_t k, std::uint32_t n = kN, bool silent_in = false)
{
    std::vector<float> il = silent_in ? std::vector<float>(n, 0.0F) : noise(k, n, 0);
    std::vector<float> ir = silent_in ? std::vector<float>(n, 0.0F) : noise(k, n, 1);
    Out o{std::vector<float>(n, 99.0F), std::vector<float>(n, 99.0F), {}};
    o.st = b.process({il.data(), n}, {ir.data(), n}, {o.l.data(), n}, {o.r.data(), n}, n, 1, kRate);
    return o;
}

bool zeros(const Out& o)
{
    for (std::size_t i = 0; i < o.l.size(); ++i)
        if (o.l[i] != 0.0F || o.r[i] != 0.0F)
            return false;
    return true;
}

// Prepared at negotiation (as smart mode now does), before any callback.
void prepare_eager(StereoBridge& b, bool engage)
{
    if (engage)
        b.engage_output_latch();
    b.note_negotiated_rate(kRate);
    static_cast<void>(b.service());
    b.set_route(true, true);
}

// Concatenation helper.
void append(std::vector<float>& l, std::vector<float>& r, const Out& o)
{
    l.insert(l.end(), o.l.begin(), o.l.end());
    r.insert(r.end(), o.r.begin(), o.r.end());
}

} // namespace

int main()
{
    // ---- not engaged: unchanged behaviour (manual mode, M12 tests) -------
    {
        StereoBridge b;
        Cycle c;
        static_cast<void>(c.run(b));
        check(b.service() == ServiceResult::prepared, "unengaged: prepared");
        c.run(b);
        check(c.audible() && !b.latch_state().engaged, "unengaged: audio passes without any route report");
    }

    // ---- closed until R1 && R2 -------------------------------------------
    {
        StereoBridge b;
        Cycle c;
        prepare(b, c);
        bool all_silent = true;
        for (int i = 0; i < 20; ++i) {
            check(c.run(b) == CallbackStatus::processed || i > 0, "latch: chain processes while closed");
            all_silent &= c.silent();
        }
        check(all_silent && !b.latch_state().open, "latch: no route reported -> 20 cycles of zeros");
        b.set_route(true, false);
        for (int i = 0; i < 5; ++i) {
            c.run(b);
            all_silent &= c.silent();
        }
        check(all_silent, "latch: R1 without R2 -> zeros");
        b.set_route(false, true);
        for (int i = 0; i < 5; ++i) {
            c.run(b);
            all_silent &= c.silent();
        }
        check(all_silent, "latch: R2 without R1 -> zeros");
        check(b.counters().latch_muted.load() >= 30, "latch: muted cycles counted");

        // ---- R4: K confirming cycles, muted, then audio ---------------------
        b.set_route(true, true);
        const int muted = cycles_until_open(b, c);
        check(muted == static_cast<int>(StereoBridge::latch_confirm_cycles),
              "R4: exactly latch_confirm_cycles (2) muted confirming cycles before audio");
        check(b.latch_state().open && b.latch_state().route_capture && b.latch_state().route_output,
              "R4: latch reported open with both routes");
        c.run(b);
        check(c.audible(), "R4: audio keeps passing");

        // ---- route loss closes immediately ----------------------------------
        b.set_route(true, false);
        c.run(b);
        check(c.silent() && !b.latch_state().open, "close: output route lost -> zeros at the next cycle");
        b.set_route(true, true);
        check(cycles_until_open(b, c) == 2, "reopen: confirmed again after the route returns");

        // ---- non-finite output closes ---------------------------------------
        const auto nf0 = b.counters().nonfinite.load();
        b.inject_nonfinite_output(1);
        c.run(b);
        check(c.silent() && !b.latch_state().open, "nonfinite: NaN output -> zeros, latch closed");
        check(b.counters().nonfinite.load() == nf0 + 1, "nonfinite: counted");
        check(cycles_until_open(b, c) == 2, "nonfinite: confirmed again with finite output");
        b.inject_nonfinite_output(5);
        bool silent5 = true;
        for (int i = 0; i < 5; ++i) {
            c.run(b);
            silent5 &= c.silent();
        }
        check(silent5, "nonfinite: repeated NaN cycles never pass");

        // ---- a new generation closes -----------------------------------------
        static_cast<void>(cycles_until_open(b, c));
        const auto g0 = b.latch_state().generation;
        static_cast<void>(c.run(b, 44100));   // rate change: silence, then re-prepare
        check(c.silent(), "generation: rate mismatch cycle silent");
        check(b.service() == ServiceResult::prepared && b.latch_state().generation == g0 + 1,
              "generation: re-prepare bumps the generation");
        c.run(b, 44100);
        check(c.silent() && !b.latch_state().open, "generation: first cycle after re-prepare muted");
        int k = 1;
        for (; k < 10; ++k) {
            c.run(b, 44100);
            if (c.audible())
                break;
        }
        check(k == 2, "generation: opens after 2 confirming cycles at the new generation");

        // reconfigure (control request) is a new generation too
        const auto g1 = b.latch_state().generation;
        check(b.reconfigure([] {}) == ciayn::backend::ReconfigureResult::prepared
                  && b.latch_state().generation == g1 + 1,
              "generation: reconfigure bumps the generation");
        c.run(b, 44100);
        check(c.silent(), "generation: muted after reconfigure");

        // ---- not-ready cycles reset confirmation ---------------------------
        b.set_route(true, true);
        static_cast<void>(cycles_until_open(b, c, 10));
        static_cast<void>(b.stop());
        c.run(b, 44100);
        check(c.silent(), "stop: zeros");
    }

    // ---- prepare failure: never opens ------------------------------------
    {
        StereoBridge b;
        Cycle c;
        b.engage_output_latch();
        b.set_route(true, true);
        b.inject_prepare_failures(1);
        static_cast<void>(c.run(b));
        check(b.service() == ServiceResult::prepare_failed, "prepare failure: reported");
        bool silent = true;
        for (int i = 0; i < 10; ++i) {
            c.run(b);
            silent &= c.silent();
        }
        check(silent && !b.latch_state().open && !b.prepared_for_graph(),
              "prepare failure: zeros, latch closed, R3 false");
    }

    // ---- R3 ----------------------------------------------------------------
    {
        StereoBridge b;
        Cycle c;
        check(!b.prepared_for_graph(), "R3: false before any audio");
        prepare(b, c);
        check(b.prepared_for_graph(), "R3: true when prepared at the observed rate");
        static_cast<void>(c.run(b, 96000));
        check(!b.prepared_for_graph(), "R3: false while the graph rate differs");
    }

    // ---- RT safety of the latch path --------------------------------------
    {
        StereoBridge b;
        Cycle c;
        prepare(b, c);
        b.set_route(true, true);
        const auto before = ciayn::test::rt_violations();
        for (int i = 0; i < 50; ++i) {
            if (i == 20)
                b.inject_nonfinite_output(2);
            if (i == 30)
                b.set_route(true, false);
            if (i == 35)
                b.set_route(true, true);
            c.run(b);
        }
        check(!ciayn::test::rt_guard_active() || ciayn::test::rt_violations() == before,
              "RT: no allocation or lock on the latch path");
    }

    // ==== M20: R4 hold ======================================================
    // Reference: an unengaged bridge given the same input processes from its
    // first cycle; its output is "everything CiAYN received, processed".
    {
        // (1) eager prepare: no not-ready cycle; (2) the confirming cycles are
        // held and released in order: the output is the reference delayed by
        // exactly K cycles, bit for bit; (3) the latch still opens only after
        // K verified cycles.
        StereoBridge b, ref;
        prepare_eager(b, true);
        prepare_eager(ref, false);
        check(b.is_ready() && b.prepared_rate() == kRate, "hold: prepared at the negotiated rate before any callback");
        std::vector<float> rl, rr, bl, br;
        int muted = 0;
        for (std::uint32_t k = 0; k < 8; ++k) {
            const Out o = cycle(b, k);
            append(rl, rr, cycle(ref, k));
            if (k < StereoBridge::latch_confirm_cycles) {
                muted += zeros(o);
                continue;
            }
            append(bl, br, o);
        }
        const std::size_t H = std::size_t{StereoBridge::latch_confirm_cycles} * kN;
        // The processed stream starts with the chain's latency (exact zeros):
        // those are drained at once (at most H), so the output is the
        // reference without them, delayed by H - D.
        std::size_t D = 0;
        while (D < H && rl[D] == 0.0F && rr[D] == 0.0F)
            ++D;
        bool same = bl.size() + H == rl.size() && D == b.latency_samples();
        for (std::size_t i = 0; same && i < bl.size(); ++i)
            same = bl[i] == rl[D + i] && br[i] == rr[D + i];
        check(b.counters().not_ready.load() == 0, "hold: eager prepare -> 0 not-ready cycles");
        check(muted == 2 && b.counters().latch_muted.load() == 2,
              "hold: R4 unchanged: the device gets zeros during the 2 confirming cycles");
        check(same, "hold: after R4 opens, the output is the processed stream from its first sample, in order "
                    "(reference minus its leading latency silence, delayed by 2 cycles - 751, bit-exact)");
        check(b.counters().hold_cycles.load() == 2 && b.counters().hold_releases.load() == 1
                  && b.latch_state().hold_frames == H - D && b.counters().hold_drained_frames.load() == D,
              "hold: 2 cycles held, released once; latency added = 2 cycles - 751 (1297 frames) while held");

        // (4) drain: exact silence at the head is skipped, never content.
        std::vector<float> bl2, br2, rl2, rr2;
        for (std::uint32_t k = 8; k < 14; ++k) {
            append(bl2, br2, cycle(b, k, kN, true));
            append(rl2, rr2, cycle(ref, k, kN, true));
        }
        check(b.latch_state().hold_frames == 0 && b.counters().hold_drained_frames.load() == H,
              "drain: exactly the held amount of silence skipped; hold empty");
        // all non-silent processed frames came out, in order
        std::vector<float> nb, nr;
        auto strip = [](const std::vector<float>& l, const std::vector<float>& r, std::vector<float>& out) {
            for (std::size_t i = 0; i < l.size(); ++i)
                if (l[i] != 0.0F || r[i] != 0.0F) {
                    out.push_back(l[i]);
                    out.push_back(r[i]);
                }
        };
        std::vector<float> all_b_l(bl), all_b_r(br), all_r_l(rl), all_r_r(rr);
        all_b_l.insert(all_b_l.end(), bl2.begin(), bl2.end());
        all_b_r.insert(all_b_r.end(), br2.begin(), br2.end());
        all_r_l.insert(all_r_l.end(), rl2.begin(), rl2.end());
        all_r_r.insert(all_r_r.end(), rr2.begin(), rr2.end());
        strip(all_b_l, all_b_r, nb);
        strip(all_r_l, all_r_r, nr);
        check(nb == nr, "drain: every non-silent processed frame reached the output, in order");
        bool steady = true;
        for (std::uint32_t k = 14; k < 20; ++k) {
            const Out o = cycle(b, k);
            const Out r = cycle(ref, k);
            steady &= o.l == r.l && o.r == r.r;
        }
        check(steady, "drain: afterwards the output equals the reference cycle by cycle (normal latency)");

        // (5) after the first opening, a re-prepare while audio flows keeps
        // the plain mute: no hold, the latency is not changed.
        const auto hc = b.counters().hold_cycles.load();
        const auto lm = b.counters().latch_muted.load();
        static_cast<void>(b.reconfigure([] {}));
        static_cast<void>(ref.reconfigure([] {}));
        bool after = true;
        for (std::uint32_t k = 20; k < 26; ++k) {
            const Out o = cycle(b, k);
            const Out r = cycle(ref, k);
            if (k >= 20 + StereoBridge::latch_confirm_cycles)
                after &= o.l == r.l && o.r == r.r;
        }
        check(b.counters().hold_cycles.load() == hc && b.counters().latch_muted.load() == lm + 2
                  && b.latch_state().hold_frames == 0 && after,
              "re-prepare while playing: plain R4 mute (2 cycles), no hold, latency unchanged afterwards");
    }
    {
        // (6) NaN in a confirming cycle at startup: discarded, never released.
        StereoBridge b, ref;
        prepare_eager(b, true);
        prepare_eager(ref, false);
        const Out h1 = cycle(b, 0);
        static_cast<void>(cycle(ref, 0));
        b.inject_nonfinite_output(1);
        const Out h2 = cycle(b, 1);
        static_cast<void>(cycle(ref, 1));
        check(zeros(h1) && zeros(h2) && b.counters().hold_discarded_frames.load() == kN
                  && b.latch_state().hold_frames == 0,
              "NaN in a confirming cycle: the held cycle is discarded, zeros");
        const Out c2 = cycle(b, 2), c3 = cycle(b, 3), c4 = cycle(b, 4);
        const Out r2 = cycle(ref, 2);
        static_cast<void>(cycle(ref, 3));
        static_cast<void>(cycle(ref, 4));
        check(zeros(c2) && zeros(c3) && c4.l == r2.l && c4.r == r2.r,
              "NaN: after 2 new verified cycles the output starts with the first of them (nothing older)");

        // NaN while draining (open, hold not empty)
        const auto disc1 = b.counters().hold_discarded_frames.load();
        b.inject_nonfinite_output(1);
        const Out n5 = cycle(b, 5);
        check(zeros(n5) && b.counters().hold_discarded_frames.load() > disc1 && b.latch_state().hold_frames == 0
                  && !b.latch_state().open,
              "NaN while draining: latch closed, held frames discarded, zeros");
    }
    {
        // (7) output disabled while holding
        StereoBridge b;
        prepare_eager(b, true);
        static_cast<void>(cycle(b, 0));
        b.set_route(true, false);
        const Out d = cycle(b, 1);
        check(zeros(d) && b.counters().hold_discarded_frames.load() == kN && b.latch_state().hold_frames == 0,
              "output disabled while holding: discarded, zeros");
    }
    {
        // (8) a graph rate other than the prepared one while holding
        StereoBridge b;
        prepare_eager(b, true);
        static_cast<void>(cycle(b, 0));
        std::vector<float> zl(kN, 0.25F), zr(kN, 0.25F), ol(kN), orr(kN);
        static_cast<void>(b.process({zl.data(), kN}, {zr.data(), kN}, {ol.data(), kN}, {orr.data(), kN}, kN, 1, 44100));
        bool z = true;
        for (std::uint32_t i = 0; i < kN; ++i)
            z &= ol[i] == 0.0F && orr[i] == 0.0F;
        check(z && b.counters().hold_discarded_frames.load() == kN && b.latch_state().hold_frames == 0,
              "rate mismatch while holding: discarded, zeros");
        check(b.service() == ServiceResult::prepared, "rate mismatch: re-prepared at the new rate");
        std::vector<float> pl(kN), pr(kN);
        bool muted = true;
        for (int c = 0; c < 2; ++c) {
            static_cast<void>(b.process({zl.data(), kN}, {zr.data(), kN}, {pl.data(), kN}, {pr.data(), kN}, kN, 1, 44100));
            for (std::uint32_t i = 0; i < kN; ++i)
                muted &= pl[i] == 0.0F && pr[i] == 0.0F;
        }
        check(muted, "rate change: R4 confirms the new generation (2 muted cycles) before anything passes");
    }
    {
        // (9) stop (engine shutdown / restart) while holding
        StereoBridge s;
        prepare_eager(s, true);
        static_cast<void>(cycle(s, 0));
        static_cast<void>(s.stop());
        const Out st = cycle(s, 1);
        check(zeros(st) && s.counters().hold_discarded_frames.load() == kN, "stop while holding: discarded, zeros");
    }
    {
        // (10) overflow: cycles too long for the ring -> that cycle is muted
        // as before, nothing partial released, no latency added.
        StereoBridge b, ref;
        prepare_eager(b, true);
        prepare_eager(ref, false);
        constexpr std::uint32_t big = 13000;   // 2 x 13000 > hold_capacity (24576)
        const Out o0 = cycle(b, 0, big), o1 = cycle(b, 1, big), o2 = cycle(b, 2, big);
        static_cast<void>(cycle(ref, 0, big));
        static_cast<void>(cycle(ref, 1, big));
        const Out r2 = cycle(ref, 2, big);
        check(zeros(o0) && zeros(o1) && b.counters().hold_overflow.load() == 1
                  && b.counters().hold_discarded_frames.load() == big,
              "overflow: the ring cannot take the cycle -> discarded, muted as before");
        check(o2.l == r2.l && o2.r == r2.r && b.latch_state().hold_frames == 0,
              "overflow: after R4 the current verified output passes with no added latency");
    }
    {
        // (11) an idle (silent) start confirms R4 without holding anything.
        StereoBridge b, ref;
        prepare_eager(b, true);
        prepare_eager(ref, false);
        for (std::uint32_t k = 0; k < 3; ++k) {
            static_cast<void>(cycle(b, k, kN, true));
            static_cast<void>(cycle(ref, k, kN, true));
        }
        const Out o = cycle(b, 3), r = cycle(ref, 3);
        check(b.counters().hold_cycles.load() == 0 && o.l == r.l && o.r == r.r,
              "silent start: no hold, no added latency; audio passes at once");
    }
    {
        // (12) never raw: with a non-identity chain (lookahead delay) the
        // output never contains an input sample at its input position.
        StereoBridge b;
        prepare_eager(b, true);
        bool raw = false;
        for (std::uint32_t k = 0; k < 6; ++k) {
            const std::vector<float> il = noise(k, kN, 0);
            const Out o = cycle(b, k);
            for (std::uint32_t i = 0; i < kN; ++i)
                raw |= o.l[i] != 0.0F && o.l[i] == il[i];
        }
        check(!raw, "never raw: no output sample equals the input sample of the same cycle position");
    }
    {
        // (13) RT safety of hold, release, drain and discard.
        StereoBridge b;
        prepare_eager(b, true);
        const auto before = ciayn::test::rt_violations();
        for (std::uint32_t k = 0; k < 40; ++k) {
            if (k == 12)
                b.inject_nonfinite_output(1);
            if (k == 20)
                static_cast<void>(b.reconfigure([] {}));   // main-thread call between cycles
            static_cast<void>(cycle(b, k, kN, k % 7 == 6));
        }
        check(!ciayn::test::rt_guard_active() || ciayn::test::rt_violations() == before,
              "RT: no allocation or lock on the hold path");
    }

    return ciayn::test::finish("output latch");
}
