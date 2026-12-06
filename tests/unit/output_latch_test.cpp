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

    return ciayn::test::finish("output latch");
}
