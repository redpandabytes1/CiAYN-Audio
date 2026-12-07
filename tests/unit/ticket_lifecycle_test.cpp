// SPDX-License-Identifier: GPL-3.0-or-later
// Ticket lifecycle (M15 §4, §5): a ticket is "applied" only after the audio
// thread processed a block with all of its values; values replaced before
// they reached audio are "superseded" (naming the replacement); failed
// reconfigurations and FIR designs are "rejected" and rolled back; shutdown
// and engine failures "cancel". Driven deterministically: the test thread
// plays both roles (StereoBridge::process() as the audio thread inside its
// own RtScope, LiveController as the control thread).
//
// Oracle: after every processed block the RT-current limiter ceiling target
// and the active FIR coefficient generation are recorded.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/dsp/fir_design.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::backend::Preset;
using ciayn::backend::PortBuffer;
using ciayn::backend::StereoBridge;
using ciayn::test::check;
using namespace std::chrono_literals;

constexpr std::uint32_t kRate = 48000;

ParamValue num(double x)
{
    ParamValue v;
    v.number = x;
    return v;
}

ParamValue bands(std::vector<ciayn::dsp::EqBand> b)
{
    ParamValue v;
    v.bands = std::move(b);
    return v;
}

double lin(double db)
{
    return ciayn::dsp::MasterLimiter::ceiling_linear_for(db);
}

struct Rig {
    StereoBridge bridge;
    std::unique_ptr<LiveController> ctl;
    std::vector<float> in_l, in_r, out_l, out_r;
    std::vector<double> ceiling_history;   // RT ceiling target per processed block
    std::vector<std::vector<float>> output; // optional capture
    std::uint32_t rate{kRate};
    std::uint64_t phase{0};

    explicit Rig(Preset preset = Preset::neutral, ControllerOptions opt = {})
        : in_l(8192), in_r(8192), out_l(8192), out_r(8192)
    {
        static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), preset));
        ctl = std::make_unique<LiveController>(bridge, preset, std::move(opt));
        block(64);   // observes the rate (silence)
        ctl->tick(); // service() prepares
        block();     // acknowledges the prepare
        ctl->tick();
    }

    ciayn::backend::CallbackStatus block(std::uint32_t n = 256)
    {
        for (std::uint32_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(phase++) / rate;
            in_l[i] = 0.4F * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * t));
            in_r[i] = 0.3F * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1300.0 * t));
        }
        const auto status = bridge.process(PortBuffer{in_l.data(), n}, PortBuffer{in_r.data(), n},
                                           PortBuffer{out_l.data(), n}, PortBuffer{out_r.data(), n},
                                           n, 1, rate);
        if (status == ciayn::backend::CallbackStatus::processed) {
            ceiling_history.push_back(bridge.chain().limiter().ceiling_target());
            output.emplace_back(out_l.begin(), out_l.begin() + n);
        }
        return status;
    }

    void run(int blocks)
    {
        for (int i = 0; i < blocks; ++i) {
            block();
            ctl->tick();
        }
    }

    const Ticket& t(std::uint64_t id) { return *ctl->ticket(id); }

    std::uint64_t set(std::vector<Change> changes, bool allow = false)
    {
        const RequestOutcome o = ctl->set_parameters(changes, allow);
        return o.ok ? o.ticket : 0;
    }

    // Ticks (with real time passing) until the ticket leaves pending, or
    // until the time-out. Optionally processes a block on every tick.
    bool wait(std::uint64_t id, bool with_audio, std::chrono::milliseconds limit = 5000ms)
    {
        const auto end = Clock::now() + limit;
        while (Clock::now() < end) {
            if (with_audio)
                block();
            ctl->tick();
            if (t(id).terminal())
                return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool ever_ceiling(double db) const
    {
        const double v = lin(db);
        return std::any_of(ceiling_history.begin(), ceiling_history.end(),
                           [v](double x) { return x == v; });
    }
};

bool contains(const std::vector<ParamId>& v, ParamId x)
{
    return std::find(v.begin(), v.end(), x) != v.end();
}

// Invariant + oracle: every applied limiter ticket's ceiling was the
// RT-current ceiling in at least one processed block; every ticket is
// terminal or explicitly pending.
void invariants(Rig& r, const char* name)
{
    bool ok = true;
    for (std::uint64_t id = 1; id <= r.ctl->tickets_issued(); ++id) {
        const Ticket* t = r.ctl->ticket(id);
        if (t == nullptr)
            continue;
        if (t->state == TicketState::applied)
            for (const auto& [p, v] : t->writes)
                if (p == ParamId::limiter_ceiling && !r.ever_ceiling(v.number))
                    ok = false;
    }
    check(ok, (std::string(name) + ": oracle - every applied ceiling was RT-current in a processed block").c_str());
}

std::vector<ciayn::dsp::EqBand> eq_a() { return {{1000.0, 6.0, 1.0}}; }
std::vector<ciayn::dsp::EqBand> eq_b() { return {{250.0, -4.0, 1.5}}; }
std::vector<ciayn::dsp::EqBand> eq_c() { return {{4000.0, 3.0, 0.7}, {120.0, 2.0, 1.0}}; }

bool active_eq_is(Rig& r, const std::vector<ciayn::dsp::EqBand>& b)
{
    ciayn::dsp::FirEqualizerConfig cfg = r.ctl->desired().equalizer;
    cfg.bands = b;
    std::vector<float> ref;
    if (ciayn::dsp::design_fir_equalizer(cfg, r.rate, ref) != ciayn::dsp::FirEqError::none)
        return false;
    const auto h = r.bridge.chain().equalizer().coefficients();
    return h.size() == ref.size() && std::equal(h.begin(), h.end(), ref.begin());
}

// ---------------------------------------------------------------------------

void live_applied()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-3.0)}});
    check(a != 0 && !r.t(a).terminal(), "live: accepted, pending before any block");
    r.ctl->tick();
    check(!r.t(a).terminal(), "live: still pending after a tick without audio");
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied && r.t(a).latency_samples == r.bridge.latency_samples(),
          "live: applied after one processed block (latency reported)");
    invariants(r, "live");
}

void suspended()
{
    Rig r;
    const std::uint64_t before = r.bridge.applied_seq();
    const auto a = r.set({{ParamId::limiter_ceiling, num(-2.0)}});
    for (int i = 0; i < 40; ++i)
        r.ctl->tick(Clock::now() + std::chrono::milliseconds(50 * i));
    check(!r.t(a).terminal() && r.bridge.applied_seq() == before && r.ctl->diagnostics().suspended,
          "suspended: pending after 2 s without cycles; applied_seq unchanged");
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied, "suspended: applied on the first block after resume");
    invariants(r, "suspended");
}

void superseded_scalars()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-3.0)}});
    const auto b = r.set({{ParamId::limiter_ceiling, num(-6.0)}});
    r.ctl->tick();
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::superseded && r.t(a).superseded_by == std::vector<std::uint64_t>{b}
              && contains(r.t(a).params_superseded, ParamId::limiter_ceiling)
              && r.t(a).params_applied.empty(),
          "superseded: A (-3) superseded_by=[B], nothing of A applied");
    check(r.t(b).state == TicketState::applied, "superseded: B (-6) applied");
    check(!r.ever_ceiling(-3.0), "superseded: -3 dB never was the RT ceiling in any processed block");
    invariants(r, "superseded");
}

void different_params()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-2.0)}});
    const auto b = r.set({{ParamId::surround_width, num(1.3)}});
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied && r.t(b).state == TicketState::applied,
          "different parameters in one step: both applied");
}

void partial_overlap()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-2.0)}, {ParamId::limiter_release, num(120.0)}});
    const auto b = r.set({{ParamId::limiter_ceiling, num(-4.0)}});
    r.block();
    r.ctl->tick();
    const Ticket& ta = r.t(a);
    check(ta.state == TicketState::superseded && ta.superseded_by == std::vector<std::uint64_t>{b}
              && ta.params_superseded == std::vector<ParamId>{ParamId::limiter_ceiling}
              && ta.params_applied == std::vector<ParamId>{ParamId::limiter_release},
          "partial overlap: A superseded (ceiling by B), release listed as applied");
    check(r.t(b).state == TicketState::applied, "partial overlap: B applied");
    invariants(r, "partial overlap");
}

void separate_cycles()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-2.0)}});
    r.block();
    r.ctl->tick();
    const auto b = r.set({{ParamId::limiter_ceiling, num(-5.0)}});
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied && r.t(b).state == TicketState::applied,
          "separate cycles: A and B both applied (each played for a block)");
    invariants(r, "separate cycles");
}

void reconfigure_ok()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-3.0)}});
    const RequestOutcome no = r.ctl->set_parameters({{ParamId::reverb_pre_delay, num(30.0)}}, false);
    check(!no.ok && no.code == "requires_reconfigure" && no.params == std::vector<std::string>{"reverb.pre_delay_ms"},
          "reconfigure: refused without allow_reconfigure (parameter named)");
    const auto rc = r.set({{ParamId::reverb_pre_delay, num(30.0)}}, true);
    const bool reported = r.ctl->tick().prepared;
    check(reported, "reconfigure completed inside the request: the next tick reports it (latency publication)");
    check(rc != 0 && r.bridge.chain().reverb().config().pre_delay_ms == 30.0
              && r.ctl->diagnostics().reconfigures == 1 && r.bridge.queued() == 0,
          "reconfigure: prepared under quiescence (queue drained)");
    r.ctl->tick();
    check(!r.t(a).terminal() && !r.t(rc).terminal(),
          "reconfigure: drained ticket and reconfigure ticket pending until the first block");
    check(!r.ctl->tick().prepared, "reconfigure completed inside the request: reported by the next tick only once");
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied && r.t(rc).state == TicketState::applied,
          "reconfigure: both applied after the first processed block");
    check(r.ever_ceiling(-3.0), "reconfigure: drained value is in effect after the prepare");
    invariants(r, "reconfigure");
}

void reconfigure_overwrite()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-3.0)}});
    const auto b = r.set({{ParamId::limiter_ceiling, num(-6.0)}});
    const auto rc = r.set({{ParamId::limiter_lookahead, num(3.0)}}, true);
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::superseded && r.t(a).superseded_by == std::vector<std::uint64_t>{b}
              && r.t(b).state == TicketState::applied && r.t(rc).state == TicketState::applied,
          "reconfigure overwrite: A superseded by B, B and the reconfigure applied");
    check(!r.ever_ceiling(-3.0) && r.t(rc).latency_samples == r.bridge.latency_samples(),
          "reconfigure overwrite: -3 never in effect; new latency reported");
    invariants(r, "reconfigure overwrite");
}

void reconfigure_rollback()
{
    Rig r;
    const double old_pd = r.ctl->desired().reverb.pre_delay_ms;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-2.5)}});
    r.bridge.inject_prepare_failures(1);
    const auto rc = r.set({{ParamId::reverb_pre_delay, num(40.0)}}, true);
    check(r.t(rc).state == TicketState::rejected && r.t(rc).error_code == "reconfigure_failed"
              && !r.t(rc).error_message.empty(),
          "prepare failure: reconfigure ticket rejected (reconfigure_failed, stage text)");
    check(r.ctl->desired().reverb.pre_delay_ms == old_pd
              && r.bridge.chain().reverb().config().pre_delay_ms == old_pd
              && r.ctl->desired().limiter.ceiling_db == -2.5,
          "prepare failure: desired configuration restored to C_old (earlier live change kept)");
    check(!r.t(a).terminal(), "prepare failure: drained live ticket pending until a block");
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied && r.t(rc).state == TicketState::rejected,
          "prepare failure: drained ticket applied on the restored chain; rejection is final");
    invariants(r, "rollback");
}

// A callback in flight makes the reconfiguration wait for quiescence; the
// periodic service() must not take over its stop request (it would prepare
// on its own and report a failure as engine_not_ready).
void reconfigure_waiting()
{
    for (const bool fail : {false, true}) {
        Rig r;
        const double old_pd = r.ctl->desired().reverb.pre_delay_ms;
        r.bridge.test_hold_callback(true);
        if (fail)
            r.bridge.inject_prepare_failures(1);
        const auto rc = r.set({{ParamId::reverb_pre_delay, num(35.0)}}, true);
        check(rc != 0 && !r.t(rc).terminal() && r.ctl->diagnostics().reconfigure_in_progress
                  && r.bridge.reconfigure_pending(),
              "reconfigure waiting for quiescence: ticket pending, in progress");
        const RequestOutcome busy = r.ctl->set_parameters({{ParamId::limiter_ceiling, num(-2.0)}}, false);
        const RequestOutcome busy2 = r.ctl->load_preset(Preset::demo, true);
        check(!busy.ok && busy.code == "reconfigure_in_progress" && !busy2.ok
                  && busy2.code == "reconfigure_in_progress",
              "set / load_preset during a reconfiguration: reconfigure_in_progress");
        for (int i = 0; i < 5; ++i)
            r.ctl->tick();
        check(!r.t(rc).terminal() && r.ctl->diagnostics().reconfigures == 0,
              "ticks while a callback is in flight: service() does not take over the prepare");
        r.bridge.test_hold_callback(false);
        r.ctl->tick();
        if (!fail) {
            check(r.ctl->diagnostics().reconfigures == 1 && !r.t(rc).terminal(),
                  "callback finished: reconfiguration prepared, ticket pending until a block");
            r.block();
            r.ctl->tick();
            check(r.t(rc).state == TicketState::applied, "waiting reconfiguration: applied after a block");
        } else {
            check(r.t(rc).state == TicketState::rejected && r.t(rc).error_code == "reconfigure_failed"
                      && r.ctl->desired().reverb.pre_delay_ms == old_pd && r.bridge.prepared_rate() == kRate,
                  "waiting reconfiguration failing: rejected (reconfigure_failed), rolled back, engine running");
        }
    }
}

void double_failure()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-2.5)}});
    r.bridge.inject_prepare_failures(2);
    const auto rc = r.set({{ParamId::reverb_pre_delay, num(40.0)}}, true);
    check(r.t(rc).state == TicketState::cancelled && r.t(rc).reason == "engine_failed"
              && r.t(a).state == TicketState::cancelled && r.t(a).reason == "engine_failed"
              && r.ctl->diagnostics().engine_failed,
          "double failure: every open ticket cancelled (engine_failed)");
    check(r.block() == ciayn::backend::CallbackStatus::not_ready, "double failure: output silent (not ready)");
}

void rate_change()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-4.0)}});
    r.rate = 44100;
    check(r.block() == ciayn::backend::CallbackStatus::rate_mismatch, "rate change: mismatch observed");
    const auto rep = r.ctl->tick();
    check(rep.prepared && r.bridge.prepared_rate() == 44100 && !r.t(a).terminal(),
          "rate change: re-prepared at 44.1 kHz, ticket still pending");
    r.block();
    r.ctl->tick();
    check(r.t(a).state == TicketState::applied, "rate change: applied after the first block at the new rate");

    Rig f;
    const auto b = f.set({{ParamId::limiter_ceiling, num(-4.0)}});
    f.bridge.inject_prepare_failures(1);
    f.rate = 96000;
    f.block();
    f.ctl->tick();
    check(f.t(b).state == TicketState::cancelled && f.t(b).reason == "engine_not_ready"
              && f.t(b).values_remain_configured && f.ctl->desired().limiter.ceiling_db == -4.0,
          "rate change failure: cancelled (engine_not_ready), values remain configured");
}

void shutdown()
{
    Rig r;
    const auto a = r.set({{ParamId::limiter_ceiling, num(-4.0)}});
    r.ctl->shutdown();
    check(r.t(a).state == TicketState::cancelled && r.t(a).reason == "shutting_down",
          "shutdown: open ticket cancelled (shutting_down)");
    const RequestOutcome o = r.ctl->set_parameters({{ParamId::limiter_ceiling, num(-1.0)}}, false);
    check(!o.ok && o.code == "shutting_down", "shutdown: later requests refused");
}

void compaction()
{
    Rig active;
    int busy = 0;
    for (int i = 0; i < 300; ++i)
        busy += active.set({{ParamId::surround_width, num(1.0 + i * 0.001)}}) == 0 ? 1 : 0;
    check(busy > 0 && active.ctl->diagnostics().compactions == 0,
          "active graph, queue full: busy (no compaction while callbacks run)");

    Rig r;
    r.ctl->tick(Clock::now() + 500ms);   // no callbacks for 500 ms: suspended
    std::vector<std::uint64_t> ids;
    for (int i = 0; i < 300; ++i)
        ids.push_back(r.set({{ParamId::surround_width, num(1.0 + i * 0.001)}}));
    const bool all = std::all_of(ids.begin(), ids.end(), [](std::uint64_t x) { return x != 0; });
    check(all && r.ctl->diagnostics().compactions >= 1, "suspended graph, queue full: compacted, all accepted");
    r.ctl->tick(Clock::now() + 600ms);
    const bool pending = std::all_of(ids.begin(), ids.end(), [&](std::uint64_t x) { return !r.t(x).terminal(); });
    check(pending, "compaction: tickets stay pending until the first block");
    r.block();
    r.ctl->tick();
    bool rest = true;
    for (std::size_t i = 0; i + 1 < ids.size(); ++i)
        rest = rest && r.t(ids[i]).state == TicketState::superseded;
    check(rest && r.t(ids.back()).state == TicketState::applied
              && r.bridge.chain().surround().width_target() == 1.0 + 299 * 0.001,
          "compaction: last applied, all earlier superseded; RT width = last value");
}

void presets()
{
    Rig r;
    const RequestOutcome same = r.ctl->load_preset(Preset::neutral, false);
    check(same.ok && r.t(same.ticket).state == TicketState::applied,
          "load_preset: same preset is applied immediately");
    const RequestOutcome no = r.ctl->load_preset(Preset::demo, false);
    check(!no.ok && no.code == "requires_reconfigure", "load_preset neutral->demo needs allow_reconfigure");
    const RequestOutcome yes = r.ctl->load_preset(Preset::demo, true);
    check(yes.ok && !r.t(yes.ticket).terminal(), "load_preset demo accepted, pending");
    r.block();
    r.ctl->tick();
    {
        ciayn::dsp::EffectChain ref;
        static_cast<void>(ciayn::backend::apply_preset(ref, Preset::demo));
        const bool cfg_equal = ref.reverb().config().pre_delay_ms == r.bridge.chain().reverb().config().pre_delay_ms
            && ref.limiter().config().ceiling_db == r.ctl->desired().limiter.ceiling_db
            && r.ctl->preset_name() == "demo";
        check(r.t(yes.ticket).state == TicketState::applied && cfg_equal,
              "load_preset demo: applied after a block; configuration equals the preset");
    }
}

void validation()
{
    Rig r;
    auto code = [&](std::vector<Change> c, bool allow = false) {
        return r.ctl->set_parameters(c, allow).code;
    };
    check(code({{ParamId::limiter_ceiling, num(3.0)}}) == "out_of_range", "out of range rejected, not clamped");
    check(code({{ParamId::limiter_ceiling, num(std::nan(""))}}) == "out_of_range", "NaN rejected");
    check(code({{ParamId::eq_tap_count, num(1024)}}, true) == "out_of_range", "even tap count rejected");
    check(code({{ParamId::limiter_ceiling, num(-1.0)}, {ParamId::surround_width, num(9.0)}}) == "out_of_range"
              && r.ctl->desired().limiter.ceiling_db == -1.0 && r.ctl->tickets_issued() == 0,
          "batch is all-or-nothing (nothing changed, no ticket)");
    check(code({{ParamId::eq_bands, bands(eq_a())}, {ParamId::limiter_ceiling, num(-2.0)}}) == "bad_request",
          "EQ mixed with another parameter: bad_request");
    check(code({{ParamId::limiter_ceiling, num(-2.0)}, {ParamId::limiter_ceiling, num(-3.0)}}) == "bad_request",
          "parameter given twice: bad_request");
    check(code({{ParamId::eq_bands, bands({{30000.0, 3.0, 1.0}})}}) == "out_of_range",
          "EQ band above Nyquist: rejected at acceptance (rate-dependent validation), never a design failure");
}

// ---- EQ (FIR design worker + slots) ------------------------------------------

void eq_applied()
{
    Rig r;
    const auto e = r.set({{ParamId::eq_bands, bands(eq_a())}});
    check(e != 0 && !r.t(e).terminal(), "EQ: accepted, pending");
    check(r.wait(e, true) && r.t(e).state == TicketState::applied && active_eq_is(r, eq_a()),
          "EQ: applied once its slot switch ran in a processed block; active coefficients = request");
    check(r.ctl->diagnostics().eq_publishes == 1 && r.bridge.chain().equalizer().illegal_writes() == 0,
          "EQ: one publication, no illegal slot write");
}

void eq_superseded_paths()
{
    // Queued (never designed) and stale (designed, discarded).
    Rig r;
    r.ctl->designer().inject(EqDesigner::Injection::slow);
    const auto e1 = r.set({{ParamId::eq_bands, bands(eq_a())}});
    r.ctl->tick();   // E1 -> worker (slow)
    const auto e2 = r.set({{ParamId::eq_bands, bands(eq_b())}});
    const auto e3 = r.set({{ParamId::eq_kaiser_beta, num(6.0)}});
    check(r.t(e1).state == TicketState::superseded && r.t(e1).superseded_by == std::vector<std::uint64_t>{e2},
          "EQ: request being designed superseded immediately by the next (result will be stale)");
    check(r.t(e2).state == TicketState::superseded && r.t(e2).superseded_by == std::vector<std::uint64_t>{e3}
              && contains(r.t(e2).params_superseded, ParamId::eq_bands),
          "EQ: queued (never designed) request superseded immediately");
    check(r.wait(e3, true) && r.t(e3).state == TicketState::applied, "EQ: newest request applied");
    check(r.t(e1).state == TicketState::superseded && r.t(e2).state == TicketState::superseded
              && r.ctl->diagnostics().stale_designs >= 1,
          "EQ: stale result discarded; superseded tickets never become applied");
    {
        auto cfg = r.ctl->desired().equalizer;
        check(cfg.kaiser_beta == 6.0 && cfg.bands.size() == eq_b().size(),
              "EQ: desired = E2 bands + E3 beta (group credited to E3)");
    }

    // READY slot freed before publication: hold publication with an
    // unfinished crossfade.
    Rig s;
    const auto f1 = s.set({{ParamId::eq_bands, bands(eq_a())}});
    for (int i = 0; i < 2000 && s.ctl->diagnostics().eq_publishes == 0; ++i) {
        s.ctl->tick();
        std::this_thread::sleep_for(1ms);
    }
    s.block(64);   // switch executed; 20 ms crossfade in progress
    s.ctl->tick();
    const auto f2 = s.set({{ParamId::eq_bands, bands(eq_b())}});
    for (int i = 0; i < 2000 && s.ctl->diagnostics().eq_state != "ready"; ++i) {
        s.ctl->tick();
        std::this_thread::sleep_for(1ms);
    }
    int ready_slot = -1;
    for (int k = 0; k < 3; ++k)
        if (s.bridge.chain().equalizer().slot_state(k) == ciayn::dsp::FirEqualizer::SlotState::ready)
            ready_slot = k;
    check(ready_slot >= 0 && s.bridge.chain().equalizer().crossfading(),
          "EQ: design READY in a slot while the crossfade blocks publication");
    const auto f3 = s.set({{ParamId::eq_bands, bands(eq_c())}});
    check(s.t(f2).state == TicketState::superseded && s.t(f2).superseded_by == std::vector<std::uint64_t>{f3}
              && s.bridge.chain().equalizer().slot_state(ready_slot) == ciayn::dsp::FirEqualizer::SlotState::free,
          "EQ: READY slot freed and its ticket superseded immediately");
    check(s.wait(f3, true) && s.t(f3).state == TicketState::applied && active_eq_is(s, eq_c())
              && s.t(f1).state == TicketState::applied,
          "EQ: F1 (played) applied, F3 applied, F2 never in audio");
    check(s.bridge.chain().equalizer().illegal_writes() == 0, "EQ: no slot written while published/in use");
}

std::vector<std::vector<float>> run_reference(int blocks, bool with_failing_request,
                                              EqDesigner::Injection inj)
{
    Rig r;
    r.output.clear();
    std::uint64_t e = 0;
    if (with_failing_request) {
        r.ctl->designer().inject(inj);
        e = r.set({{ParamId::eq_bands, bands(eq_a())}});
    }
    for (int i = 0; i < blocks; ++i) {
        r.block();
        r.ctl->tick();
        if (e != 0 && !r.t(e).terminal())
            std::this_thread::sleep_for(2ms);
    }
    return r.output;
}

void eq_design_failure()
{
    for (const auto inj : {EqDesigner::Injection::fail, EqDesigner::Injection::throw_bad_alloc,
                           EqDesigner::Injection::wrong_length}) {
        Rig r;
        const auto before = r.ctl->desired().equalizer;
        r.ctl->designer().inject(inj);
        const auto e = r.set({{ParamId::eq_bands, bands(eq_a())}});
        check(r.wait(e, true) && r.t(e).state == TicketState::rejected && r.t(e).error_code == "design_failed",
              "design failure: ticket rejected (design_failed)");
        check(r.ctl->desired().equalizer.bands.size() == before.bands.size()
                  && r.bridge.chain().equalizer().config().bands.size() == before.bands.size()
                  && r.ctl->diagnostics().eq_publishes == 0 && r.bridge.chain().equalizer().slot_fills() == 0,
              "design failure: desired EQ rolled back to the effective design; no slot taken, nothing published");
        const auto e2 = r.set({{ParamId::eq_bands, bands(eq_b())}});
        check(r.wait(e2, true) && r.t(e2).state == TicketState::applied && active_eq_is(r, eq_b()),
              "design failure: worker still alive; the next EQ request is applied");
    }

    // Audio continuous and bit-identical to running with no request.
    const auto ref = run_reference(60, false, EqDesigner::Injection::none);
    const auto got = run_reference(60, true, EqDesigner::Injection::throw_bad_alloc);
    check(ref == got, "design failure: output bit-identical to running without the request");

    // Failure of an already superseded job: ignored.
    Rig s;
    s.ctl->designer().inject(EqDesigner::Injection::fail);
    const auto a = s.set({{ParamId::eq_bands, bands(eq_a())}});
    s.ctl->tick();   // A designing (will fail)
    const auto b = s.set({{ParamId::eq_bands, bands(eq_b())}});
    check(s.wait(b, true) && s.t(b).state == TicketState::applied && s.t(a).state == TicketState::superseded
              && s.ctl->diagnostics().design_failures == 0,
          "design failure of a superseded job: ignored, ticket stays superseded");

    // Reconfigure after a design failure prepares the restored design.
    Rig q;
    q.ctl->designer().inject(EqDesigner::Injection::fail);
    const auto f = q.set({{ParamId::eq_bands, bands(eq_a())}});
    static_cast<void>(q.wait(f, true));
    const auto rc = q.set({{ParamId::eq_tap_count, num(511)}}, true);
    q.block();
    q.ctl->tick();
    check(q.t(rc).state == TicketState::applied && active_eq_is(q, {})
              && q.bridge.chain().equalizer().prepared_taps() == 511,
          "reconfigure after a design failure: prepared with the restored (flat) design");
}

void eq_worker_unavailable()
{
    ControllerOptions opt;
    opt.inject_worker_start_failure = true;
    Rig r(Preset::neutral, opt);
    check(!r.ctl->eq_live() && r.ctl->effective_class(ParamId::eq_bands) == ParamClass::reconfigure,
          "worker start failure: eq_live false, EQ class reconfigure");
    const RequestOutcome no = r.ctl->set_parameters({{ParamId::eq_bands, bands(eq_a())}}, false);
    check(!no.ok && no.code == "requires_reconfigure", "worker start failure: EQ needs allow_reconfigure");
    const auto e = r.set({{ParamId::eq_bands, bands(eq_a())}}, true);
    r.block();
    r.ctl->tick();
    check(r.t(e).state == TicketState::applied && active_eq_is(r, eq_a()),
          "worker start failure: EQ through reconfigure applied; other controls unaffected");
    const auto l = r.set({{ParamId::limiter_ceiling, num(-2.0)}});
    r.block();
    r.ctl->tick();
    check(r.t(l).state == TicketState::applied, "worker start failure: live controls still work");
}

void eq_reconfigure_in_flight()
{
    Rig r;
    r.ctl->designer().inject(EqDesigner::Injection::slow);
    const auto e = r.set({{ParamId::eq_bands, bands(eq_a())}});
    r.ctl->tick();   // designing (slow)
    const auto rc = r.set({{ParamId::reverb_pre_delay, num(25.0)}}, true);
    r.block();
    r.ctl->tick();
    check(r.t(e).state == TicketState::applied && r.t(rc).state == TicketState::applied && active_eq_is(r, eq_a()),
          "reconfigure with a design in flight: EQ covered by the prepare, applied after a block");
    std::this_thread::sleep_for(300ms);
    r.run(3);
    check(r.ctl->diagnostics().stale_designs == 1 && r.ctl->diagnostics().eq_publishes == 0,
          "reconfigure with a design in flight: the late result is discarded as stale");
}

void eq_shutdown_in_flight()
{
    Rig r;
    r.ctl->designer().inject(EqDesigner::Injection::slow);
    const auto e = r.set({{ParamId::eq_bands, bands(eq_a())}});
    r.ctl->tick();
    const auto t0 = Clock::now();
    r.ctl->shutdown();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    check(r.t(e).state == TicketState::cancelled && r.t(e).reason == "shutting_down" && !r.ctl->designer().running(),
          "shutdown with a design in progress: worker joined, ticket cancelled");
    check(ms < 1000.0, "shutdown join bounded by the design in progress");
}

void expiry()
{
    Rig r;
    for (int i = 0; i < 1100; ++i)
        static_cast<void>(r.ctl->load_preset(Preset::neutral, false));
    bool expired = false;
    check(r.ctl->ticket(1, &expired) == nullptr && expired, "ticket ring: oldest ids expired");
    check(r.ctl->ticket(1100, &expired) != nullptr && !expired, "ticket ring: recent ids kept");
    check(r.ctl->ticket(5000, &expired) == nullptr && !expired, "ticket ring: unknown id is not 'expired'");
}

} // namespace

int main()
{
    live_applied();
    suspended();
    superseded_scalars();
    different_params();
    partial_overlap();
    separate_cycles();
    reconfigure_ok();
    reconfigure_overwrite();
    reconfigure_rollback();
    reconfigure_waiting();
    double_failure();
    rate_change();
    shutdown();
    compaction();
    presets();
    validation();
    eq_applied();
    eq_superseded_paths();
    eq_design_failure();
    eq_worker_unavailable();
    eq_reconfigure_in_flight();
    eq_shutdown_in_flight();
    expiry();
    return ciayn::test::finish("ticket lifecycle");
}
