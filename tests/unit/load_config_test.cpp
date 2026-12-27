// SPDX-License-Identifier: GPL-3.0-or-later
// Complete-configuration loads (M17 §3): load_config is all or nothing on
// each of its paths (nothing / live batch / staged EQ composite /
// reconfigure), the preset identity and "modified" state, adopt / detach,
// the self-check for a deleted preset file and the start-up rate check.
//
// Driven deterministically like ticket_lifecycle_test: the test thread
// plays the audio thread (StereoBridge::process, inside its RtScope) and
// the control thread. Oracle: after every processed block the active FIR
// generation and the live ramp targets (limiter ceiling, surround width)
// are recorded, so a preset split across cycles would be visible.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/dsp/fir_design.hpp>
#include <ciayn/presets/preset_store.hpp>
#include <ciayn/presets/probe.hpp>

#include "rt_guard.hpp"
#include "test_check.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::backend::PortBuffer;
using ciayn::backend::Preset;
using ciayn::backend::StereoBridge;
using ciayn::test::check;
using namespace std::chrono_literals;

ChainConfig factory(Preset p)
{
    ciayn::dsp::EffectChain scratch;
    static_cast<void>(ciayn::backend::apply_preset(scratch, p));
    return ChainConfig::from(scratch);
}

PresetIdentity custom(const std::string& id = "0123456789abcdef0123456789abcdef", const std::string& name = "P",
                      std::uint64_t rev = 1)
{
    return PresetIdentity::custom(id, name, rev);
}

struct Sample {
    int slot;
    std::uint32_t generation;
    double ceiling;
    double width;
};

struct Rig {
    StereoBridge bridge;
    std::unique_ptr<LiveController> ctl;
    std::vector<float> in_l, in_r, out_l, out_r;
    std::vector<Sample> history;
    std::uint32_t rate{48000};
    std::uint64_t phase{0};

    // prepare = false: no audio yet (the engine is not prepared).
    explicit Rig(Preset preset = Preset::neutral, bool prepare = true, ControllerOptions opt = {})
        : in_l(8192), in_r(8192), out_l(8192), out_r(8192)
    {
        static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), preset));
        ctl = std::make_unique<LiveController>(bridge, preset, std::move(opt));
        if (prepare)
            start();
    }
    Rig(const ChainConfig& cfg, PresetIdentity identity, std::uint32_t r, bool prepare = true)
        : in_l(8192), in_r(8192), out_l(8192), out_r(8192), rate(r)
    {
        static_cast<void>(cfg.store(bridge.chain()));
        ctl = std::make_unique<LiveController>(bridge, std::move(identity));
        if (prepare)
            start();
    }

    void start()
    {
        block(64);   // observes the rate
        ctl->tick();
        block();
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
                                           PortBuffer{out_l.data(), n}, PortBuffer{out_r.data(), n}, n, 1, rate);
        if (status == ciayn::backend::CallbackStatus::processed)
            history.push_back({bridge.chain().equalizer().active_slot(), bridge.chain().equalizer().active_generation(),
                               bridge.chain().limiter().ceiling_target(),
                               bridge.chain().surround().width_target()});
        return status;
    }

    const Ticket& t(std::uint64_t id) { return *ctl->ticket(id); }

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

    std::uint64_t load(const ChainConfig& c, const PresetIdentity& id = custom(), bool allow = false)
    {
        const RequestOutcome o = ctl->load_config(c, id, allow);
        return o.ok ? o.ticket : 0;
    }
};

double lin(double db)
{
    return ciayn::dsp::MasterLimiter::ceiling_linear_for(db);
}

// Index of the first recorded block where f() holds (-1: none).
template <typename F>
long first_block(const Rig& r, F f)
{
    for (std::size_t i = 0; i < r.history.size(); ++i)
        if (f(r.history[i]))
            return static_cast<long>(i);
    return -1;
}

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

// (a) Whole-configuration validation.
void validation()
{
    Rig r;
    const ChainConfig before = r.ctl->desired();
    const auto issued = r.ctl->tickets_issued();
    ChainConfig bad = before;
    bad.surround.width = 0.5;
    bad.limiter.ceiling_db = 3.0;   // out of range
    const RequestOutcome o = r.ctl->load_config(bad, custom(), true);
    check(!o.ok && o.code == "out_of_range" && r.ctl->tickets_issued() == issued
              && same_config(r.ctl->desired(), before) && r.ctl->identity().source == PresetIdentity::Source::factory,
          "(a) one invalid value: whole preset rejected, no ticket, nothing changed");

    // The protocol's parameter-set parser: complete sets only, unknown ids named.
    json::Value full = config_json(before);
    ChainConfig parsed;
    check(!parse_parameter_set(full, true, parsed) && same_config(parsed, before),
          "(a) complete parameter set parses to the same configuration");
    json::Value missing = json::Value::object();
    for (const auto& [k, v] : full.members())
        if (k != "reverb.wet")
            missing.set(k, v);
    auto e = parse_parameter_set(missing, true, parsed);
    check(e && e->code == "invalid_value" && e->message.find("reverb.wet") != std::string::npos,
          "(a) incomplete set rejected, the missing id named");
    json::Value unknown = full;
    unknown.set("reverb.colour", 1.0);
    e = parse_parameter_set(unknown, true, parsed);
    check(e && e->code == "unknown_parameter" && e->message.find("reverb.colour") != std::string::npos,
          "(a) unknown id rejected, named");
}

// (b) Live-only differences: one batch, one cycle.
void live_only()
{
    Rig r;
    ChainConfig c = r.ctl->desired();
    c.limiter.ceiling_db = -4.0;
    c.surround.width = 0.4;
    c.clarity.intensity = 0.3;
    const auto id = r.load(c);
    const std::size_t from = r.history.size();
    check(id != 0 && r.wait(id, true) && r.t(id).state == TicketState::applied,
          "(b) live-only preset: applied");
    const long a = first_block(r, [](const Sample& s) { return s.ceiling == lin(-4.0); });
    const long b = first_block(r, [](const Sample& s) { return s.width == 0.4; });
    check(a >= static_cast<long>(from) && a == b, "(b) every live value reached audio in the same cycle");
    check(r.ctl->identity().source == PresetIdentity::Source::custom && r.ctl->preset_name() == "P"
              && !r.ctl->preset_modified() && same_config(r.ctl->desired(), c),
          "(b) identity custom, not modified, desired = preset");

    // No difference at all: applied at once, identity set.
    const auto same = r.load(c, custom("ffffffffffffffffffffffffffffffff", "Q"));
    check(same != 0 && r.t(same).state == TicketState::applied && r.ctl->preset_name() == "Q",
          "no difference: applied at once, identity updated");
}

// (c) EQ + live differences: staged, then one batch with the EQ switch.
void composite()
{
    Rig r;
    const ChainConfig before = r.ctl->desired();
    ChainConfig c = before;
    c.equalizer.bands = {{1000.0, 6.0, 1.0}};
    c.limiter.ceiling_db = -5.0;
    c.surround.width = 0.6;
    const std::uint32_t gen0 = r.bridge.chain().equalizer().active_generation();
    const int slot0 = r.bridge.chain().equalizer().active_slot();
    r.ctl->designer().inject(EqDesigner::Injection::slow);
    const auto id = r.load(c);
    check(id != 0 && !r.t(id).terminal(), "(c) EQ + live preset accepted, pending");
    r.ctl->tick();
    r.block();
    r.ctl->tick();
    check(same_config(r.ctl->desired(), before) && r.history.back().ceiling == lin(before.limiter.ceiling_db)
              && r.history.back().generation == gen0 && r.history.back().slot == slot0 && r.ctl->identity().source == PresetIdentity::Source::factory,
          "(c) while designing: desired values, audio and identity unchanged");
    check(r.ctl->set_parameters({{ParamId::limiter_ceiling, ParamValue{-2.0, {}}}}, false).code
                  == "reconfigure_in_progress"
              && r.ctl->load_config(before, custom(), true).code == "reconfigure_in_progress"
              && r.ctl->adopt_preset(custom(), &before).code == "reconfigure_in_progress"
              && r.ctl->detach_preset("x").code == "reconfigure_in_progress",
          "(c) other mutations while staged: reconfigure_in_progress");
    r.ctl->designer().inject(EqDesigner::Injection::none);
    const std::size_t from = r.history.size();
    check(r.wait(id, true) && r.t(id).state == TicketState::applied, "(c) applied after the design");
    const long g = first_block(r, [&](const Sample& s) { return s.slot != slot0 || s.generation != gen0; });
    const long a = first_block(r, [](const Sample& s) { return s.ceiling == lin(-5.0); });
    const long w = first_block(r, [](const Sample& s) { return s.width == 0.6; });
    check(g >= static_cast<long>(from) && g == a && a == w,
          "(c) EQ switch and every live update reached audio in the same cycle (one batch)");
    check(active_eq_is(r, c.equalizer.bands) && r.ctl->diagnostics().eq_publishes == 1
              && r.bridge.chain().equalizer().rejected_switches() == 0 && same_config(r.ctl->desired(), c)
              && !r.ctl->preset_modified() && r.ctl->identity().source == PresetIdentity::Source::custom,
          "(c) active FIR = preset EQ, one publication, identity custom, not modified");
}

// (d) Design failure: nothing changes.
void composite_design_failure()
{
    for (const auto inj : {EqDesigner::Injection::fail, EqDesigner::Injection::throw_bad_alloc}) {
        Rig r;
        const ChainConfig before = r.ctl->desired();
        ChainConfig c = before;
        c.equalizer.bands = {{1000.0, 6.0, 1.0}};
        c.limiter.ceiling_db = -5.0;
        r.ctl->designer().inject(inj);
        const auto id = r.load(c);
        check(r.wait(id, true) && r.t(id).state == TicketState::rejected && r.t(id).error_code == "design_failed",
              "(d) design failure: rejected design_failed");
        r.block();
        check(same_config(r.ctl->desired(), before) && same_config(ChainConfig::from(r.bridge.chain()), before)
                  && first_block(r, [](const Sample& s) { return s.ceiling == lin(-5.0); }) < 0
                  && r.ctl->diagnostics().eq_publishes == 0 && r.bridge.queued() == 0
                  && r.ctl->identity().source == PresetIdentity::Source::factory && !r.ctl->preset_modified(),
              "(d) design failure: all 21 values, audio and identity unchanged, nothing pushed");
        r.ctl->designer().inject(EqDesigner::Injection::none);
        const auto again = r.load(c);
        check(r.wait(again, true) && r.t(again).state == TicketState::applied,
              "(d) the next load works (worker alive)");
    }
}

// (e) Reconfigure-class differences.
void reconfigure()
{
    Rig r;
    ChainConfig c = r.ctl->desired();
    c.limiter.lookahead_ms = 2.0;
    c.limiter.ceiling_db = -3.0;
    const RequestOutcome no = r.ctl->load_config(c, custom(), false);
    check(!no.ok && no.code == "requires_reconfigure" && no.params.size() == 1
              && no.params[0] == "limiter.lookahead_ms",
          "(e) without allow_reconfigure: requires_reconfigure, listing the parameter");
    const auto id = r.load(c, custom(), true);
    check(r.wait(id, true) && r.t(id).state == TicketState::applied && same_config(r.ctl->desired(), c)
              && r.ctl->diagnostics().reconfigures == 1 && r.ctl->preset_name() == "P",
          "(e) with allow: one reconfiguration, applied");

    Rig f;
    const ChainConfig before = f.ctl->desired();
    f.bridge.inject_prepare_failures(1);
    const auto bad = f.load(c, custom(), true);
    check(f.wait(bad, true) && f.t(bad).state == TicketState::rejected
              && f.t(bad).error_code == "reconfigure_failed" && same_config(f.ctl->desired(), before)
              && f.ctl->identity().source == PresetIdentity::Source::factory && f.ctl->preset_name() == "neutral"
              && !f.ctl->preset_modified(),
          "(e) prepare failure: rejected, values, identity and snapshot rolled back");
}

// (f) Suspended graph: pending until audio resumes (live and staged).
void suspended()
{
    for (bool eq : {false, true}) {
        Rig r;
        ChainConfig c = r.ctl->desired();
        c.limiter.ceiling_db = -6.0;
        if (eq)
            c.equalizer.bands = {{500.0, -3.0, 1.0}};
        const auto id = r.load(c);
        for (int i = 0; i < 400 && !r.t(id).terminal(); ++i) {
            r.ctl->tick(Clock::now() + std::chrono::milliseconds(5 * i));
            std::this_thread::sleep_for(1ms);
        }
        check(!r.t(id).terminal(), eq ? "(f) staged: pending without audio" : "(f) live: pending without audio");
        check(r.wait(id, true) && r.t(id).state == TicketState::applied,
              eq ? "(f) staged: applied when audio resumes" : "(f) live: applied when audio resumes");
    }
}

// (g) Supersession.
void superseded()
{
    Rig r;
    ChainConfig a = r.ctl->desired();
    a.limiter.ceiling_db = -3.0;
    a.surround.width = 0.5;
    const auto ta = r.load(a);
    const RequestOutcome s = r.ctl->set_parameters({{ParamId::limiter_ceiling, ParamValue{-7.0, {}}}}, false);
    check(s.ok && r.wait(s.ticket, true) && r.t(ta).state == TicketState::superseded
              && r.t(ta).params_superseded.size() == 1 && r.t(ta).params_superseded[0] == ParamId::limiter_ceiling
              && r.t(ta).params_applied.size() == 1 && r.t(ta).params_applied[0] == ParamId::surround_width,
          "(g) load_config then set_parameters: honest partial credit (width applied, ceiling superseded)");
    check(r.ctl->preset_modified(), "(g) changed after the load: modified");

    Rig q;
    ChainConfig x = q.ctl->desired();
    x.limiter.ceiling_db = -3.0;
    x.surround.width = 0.5;
    ChainConfig y = x;
    y.limiter.ceiling_db = -4.0;
    y.surround.width = 0.8;
    const auto tx = q.load(x, custom("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "X"));
    const auto ty = q.load(y, custom("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "Y"));
    check(q.wait(ty, true) && q.t(ty).state == TicketState::applied && q.t(tx).state == TicketState::superseded
              && q.ctl->preset_name() == "Y" && !q.ctl->preset_modified(),
          "(g) two loads in a row: the first superseded by the second");
}

// (h) Not yet prepared: deferred to the first prepare.
void not_prepared()
{
    Rig r(Preset::neutral, false);
    ChainConfig c = r.ctl->desired();
    c.limiter.ceiling_db = -4.0;
    c.equalizer.bands = {{2000.0, 4.0, 1.0}};
    const auto id = r.load(c);
    check(id != 0 && !r.t(id).terminal(), "(h) before the first prepare: accepted, pending");
    r.start();
    check(r.wait(id, true) && r.t(id).state == TicketState::applied && active_eq_is(r, c.equalizer.bands)
              && r.history.front().ceiling == lin(-4.0),
          "(h) applied by the first prepare (preset values from the first block)");
}

// (i) adopt_preset, (j) exact modified state.
void adopt_and_modified()
{
    Rig r;
    const RequestOutcome s = r.ctl->set_parameters({{ParamId::limiter_ceiling, ParamValue{-2.0, {}}}}, false);
    static_cast<void>(r.wait(s.ticket, true));
    check(r.ctl->preset_modified(), "(j) a change: modified");
    const RequestOutcome back = r.ctl->set_parameters({{ParamId::limiter_ceiling, ParamValue{-1.0, {}}}}, false);
    static_cast<void>(r.wait(back.ticket, true));
    check(!r.ctl->preset_modified(), "(j) changed back: not modified (exact comparison)");

    const RequestOutcome s2 = r.ctl->set_parameters({{ParamId::limiter_ceiling, ParamValue{-2.0, {}}}}, false);
    static_cast<void>(r.wait(s2.ticket, true));
    const ChainConfig snap = r.ctl->desired();
    const auto issued = r.ctl->tickets_issued();
    const RequestOutcome ok = r.ctl->adopt_preset(custom("cccccccccccccccccccccccccccccccc", "Saved", 1), &snap);
    check(ok.ok && r.ctl->identity().source == PresetIdentity::Source::custom && r.ctl->preset_name() == "Saved"
              && !r.ctl->preset_modified() && r.ctl->tickets_issued() == issued && r.bridge.queued() == 0,
          "(i) adopt with equal values: identity custom, not modified, no ticket, nothing queued");
    ChainConfig other = snap;
    other.surround.width = 0.1;
    const RequestOutcome no = r.ctl->adopt_preset(custom("dddddddddddddddddddddddddddddddd", "Other"), &other);
    check(!no.ok && no.code == "conflict" && no.params.size() == 1 && no.params[0] == "surround.width"
              && r.ctl->preset_name() == "Saved",
          "(i) adopt with different values: conflict naming them, identity unchanged");
    const RequestOutcome rn = r.ctl->adopt_preset(custom("cccccccccccccccccccccccccccccccc", "Renamed", 2), nullptr);
    check(rn.ok && r.ctl->preset_name() == "Renamed" && r.ctl->identity().revision == 2,
          "(i) rename only: name and revision follow");
    check(r.ctl->adopt_preset(custom("eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee", "X"), nullptr).code == "conflict",
          "(i) rename of a preset that is not active: conflict");
}

// (k) Start-up identity and the first-prepare rate check.
void startup()
{
    ChainConfig c = factory(Preset::demo);
    c.limiter.ceiling_db = -10.0;
    Rig r(c, custom("1111111111111111111111111111111a", "Start"), 48000);
    check(r.history.size() >= 1 && r.history.front().ceiling == lin(-10.0)
              && r.ctl->identity().source == PresetIdentity::Source::custom && !r.ctl->preset_modified()
              && r.ctl->startup_report().error.empty(),
          "(k) custom start-up preset: in effect from the first processed block, identity custom");

    ChainConfig hot = c;
    hot.reverb.damping_frequency_hz = 20000.0;   // valid at 48 kHz, not at 44.1 kHz
    Rig ok48(hot, custom(), 48000);
    check(ok48.ctl->startup_report().error.empty() && ok48.ctl->desired().reverb.damping_frequency_hz == 20000.0,
          "(k) rate check at 48 kHz: preset kept");
    Rig r44(hot, custom(), 44100);
    check(r44.bridge.prepared_rate() == 44100 && r44.ctl->preset_name() == "neutral"
              && same_config(r44.ctl->desired(), factory(Preset::neutral))
              && r44.ctl->startup_report().loaded == "neutral"
              && r44.ctl->startup_report().error.find("44100") != std::string::npos
              && !r44.ctl->diagnostics().engine_failed && r44.history.size() >= 1,
          "(k) not valid at 44.1 kHz: neutral before the first prepare, error reported, audio flowing");
}

// (k2) Detach and the self-check.
void detach()
{
    const std::string id = "2222222222222222222222222222222b";
    ChainConfig c = factory(Preset::demo);
    Rig r(c, custom(id, "Doomed", 4), 48000);
    const ChainConfig before = r.ctl->desired();
    const auto issued = r.ctl->tickets_issued();
    const std::size_t queued = r.bridge.queued();
    const RequestOutcome d = r.ctl->detach_preset(id);
    const PresetIdentity& now = r.ctl->identity();
    check(d.ok && now.source == PresetIdentity::Source::unsaved && now.name == "unsaved" && now.id.empty()
              && now.detached_id == id && now.detached_name == "Doomed" && now.detached_reason == "deleted"
              && r.ctl->preset_modified(),
          "(k2) detach: unsaved, detached_from recorded, modified");
    check(same_config(r.ctl->desired(), before) && r.ctl->tickets_issued() == issued && r.bridge.queued() == queued,
          "(k2) detach: all values unchanged, no ticket, nothing queued");
    check(r.ctl->detach_preset(id).ok && r.ctl->identity().detached_id == id, "(k2) detach again: idempotent");
    check(r.ctl->detach_preset("3333333333333333333333333333333c").code == "conflict"
              && r.ctl->identity().detached_id == id,
          "(k2) detach of another id: conflict, no change");

    // Self-check: the file disappears behind the engine's back.
    char tmpl[] = "/tmp/ciayn-loadcfg-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr) {
        check(false, "mkdtemp");
        return;
    }
    const std::string dir = tmpl;
    { std::ofstream f(dir + "/" + id + ".json"); f << "{}"; }
    Rig s(c, custom(id, "Watched"), 48000);
    s.ctl->set_preset_dir(Fd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
    const auto t0 = Clock::now() + 10s;
    s.ctl->check_active_preset(t0);
    check(s.ctl->identity().source == PresetIdentity::Source::custom, "(k2) self-check: file present, still custom");
    std::filesystem::remove(dir + "/" + id + ".json");
    s.ctl->check_active_preset(t0 + 500ms);
    const bool throttled = s.ctl->identity().source == PresetIdentity::Source::custom;
    s.ctl->check_active_preset(t0 + 1001ms);
    check(throttled && s.ctl->identity().source == PresetIdentity::Source::unsaved
              && s.ctl->identity().detached_reason == "missing",
          "(k2) self-check: file gone -> unsaved (missing) within 1 s, at most once per second");
    {
        // The client that deleted the file detaches after the self-check
        // already did (ciayn-ctl delete race): its "deleted" replaces
        // "missing"; nothing else changes.
        const ChainConfig was = s.ctl->desired();
        const auto issued0 = s.ctl->tickets_issued();
        const std::size_t queued0 = s.bridge.queued();
        const RequestOutcome late = s.ctl->detach_preset(id);
        const PresetIdentity& li = s.ctl->identity();
        check(late.ok && li.source == PresetIdentity::Source::unsaved && li.detached_id == id
                  && li.detached_name == "Watched" && li.detached_reason == "deleted" && s.ctl->preset_modified()
                  && same_config(s.ctl->desired(), was) && s.ctl->tickets_issued() == issued0
                  && s.bridge.queued() == queued0,
              "(k2) late client detach after the self-check: ok, reason 'deleted', values/tickets/queue unchanged");
        check(s.ctl->detach_preset(id, "missing").ok && s.ctl->identity().detached_reason == "deleted",
              "(k2) a later 'missing' does not replace 'deleted'");
    }
    std::filesystem::remove_all(dir);

    Rig n(c, custom(id, "NoDir"), 48000);
    n.ctl->check_active_preset(Clock::now() + 10s);
    check(n.ctl->identity().source == PresetIdentity::Source::custom, "(k2) no preset directory: no self-check");
}

// M18 §4.7: the self-check with the preset library's probe detects a
// replaced file (another process, e.g. ciayn-presets), not only a deleted
// one, and never touches the audio.
void probe_self_check()
{
    char tmpl[] = "/tmp/ciayn-probe-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr) {
        check(false, "mkdtemp");
        return;
    }
    const std::string dir = std::string(tmpl) + "/presets";
    ciayn::presets::PresetStore store;   // "another process"
    static_cast<void>(store.open(dir, true));
    const ChainConfig c = factory(Preset::demo);
    ciayn::presets::Preset p;
    static_cast<void>(store.create("Watched", "", c, {}, 0, p));

    const auto make = [&](Rig& r, ciayn::presets::StoreProbe*& probe) {
        auto pr = std::make_unique<ciayn::presets::StoreProbe>(Fd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
        probe = pr.get();
        r.ctl->set_preset_probe(std::move(pr));
    };
    auto t = Clock::now() + 10s;
    const auto tick = [&](Rig& r) {
        t += 1001ms;
        r.ctl->check_active_preset(t);
    };

    Rig r(c, custom(p.id, "Watched", p.revision), 48000);
    ciayn::presets::StoreProbe* probe = nullptr;
    make(r, probe);
    tick(r);
    const auto reads = probe->file_reads();
    tick(r);
    check(r.ctl->identity().source == PresetIdentity::Source::custom && reads == 1 && probe->file_reads() == 1,
          "(m18) probe: unchanged file stays custom; an unchanged stat is not read again");

    // A rename elsewhere: name and revision follow, not modified.
    ciayn::presets::Preset q;
    static_cast<void>(store.rename(p.id, p.revision, "Renamed", nullptr, q));
    tick(r);
    check(r.ctl->identity().source == PresetIdentity::Source::custom && r.ctl->identity().name == "Renamed"
              && r.ctl->identity().revision == q.revision && !r.ctl->preset_modified(),
          "(m18) renamed by another process: still custom, name and revision refreshed, not modified");

    // The lock held by a writer: no verdict this round; detected after.
    ChainConfig other = c;
    other.limiter.ceiling_db = -9.0;
    {
        ciayn::control::DirLock held;
        std::string error;
        static_cast<void>(held.lock(store.dir_fd(), ".lock", ciayn::control::DirLock::Kind::exclusive, 1000ms, error));
        // Replace the content behind the lock (as a restore would).
        ciayn::presets::Preset w = q;
        w.config = other;
        ++w.revision;
        static_cast<void>(ciayn::control::write_atomic(store.dir_fd(), p.id + ".json", ciayn::presets::serialize(w),
                                                       ciayn::control::WriteMode::replace, error));
        tick(r);
        check(r.ctl->identity().source == PresetIdentity::Source::custom,
              "(m18) library locked by a writer: no verdict this round (never reads during a change)");
    }
    const ChainConfig before = r.ctl->desired();
    const auto issued = r.ctl->tickets_issued();
    const std::size_t queued = r.bridge.queued();
    tick(r);
    check(r.ctl->identity().source == PresetIdentity::Source::unsaved && r.ctl->identity().detached_reason == "replaced"
              && r.ctl->identity().detached_id == p.id && r.ctl->preset_modified(),
          "(m18) replaced content: unsaved, detached_from reason 'replaced', modified");
    check(r.ctl->detach_preset(p.id).ok && r.ctl->identity().detached_reason == "replaced",
          "(m18) replaced: a later client 'deleted' detach keeps the reason 'replaced'");
    check(same_config(r.ctl->desired(), before) && r.ctl->tickets_issued() == issued && r.bridge.queued() == queued,
          "(m18) replaced: all 21 values unchanged, no ticket, nothing queued");

    // ciayn-presets update with other values, through the store API.
    Rig u(c, custom(p.id, "Renamed", 0), 48000);
    ciayn::presets::StoreProbe* up = nullptr;
    make(u, up);
    ciayn::presets::Preset cur;
    static_cast<void>(store.read(p.id, cur));
    static_cast<void>(store.update(p.id, cur.revision, c, cur));   // back to c: matches what u loaded
    tick(u);
    check(u.ctl->identity().source == PresetIdentity::Source::custom && u.ctl->identity().revision == cur.revision,
          "(m18) the file now equals the loaded values: custom, revision refreshed");
    static_cast<void>(store.update(p.id, cur.revision, other, cur));
    tick(u);
    check(u.ctl->identity().source == PresetIdentity::Source::unsaved && u.ctl->identity().detached_reason == "replaced",
          "(m18) updated elsewhere with other values: detached as replaced within 1 s");

    // The running values saved elsewhere (a GUI "Update preset" before its adopt).
    static_cast<void>(store.update(p.id, cur.revision, c, cur));
    Rig s(c, custom(p.id, "Renamed", cur.revision), 48000);
    ciayn::presets::StoreProbe* sp = nullptr;
    make(s, sp);
    tick(s);
    const RequestOutcome set = s.ctl->set_parameters({{ParamId::limiter_ceiling, ParamValue{-9.0, {}}}}, false);
    static_cast<void>(s.wait(set.ticket, true));
    // Now desired != loaded; the running values are written to the file.
    static_cast<void>(store.update(p.id, cur.revision, s.ctl->desired(), cur));
    tick(s);
    check(s.ctl->identity().source == PresetIdentity::Source::custom && !s.ctl->preset_modified()
              && s.ctl->identity().revision == cur.revision,
          "(m18) the running values saved elsewhere: stays custom, not modified");

    // Garbage, an interrupted restore, deletion.
    Rig g(c, custom(p.id, "X", 0), 48000);
    ciayn::presets::StoreProbe* gp = nullptr;
    make(g, gp);
    { std::ofstream f(dir + "/.restore-journal"); f << "{}"; }
    { std::ofstream f(dir + "/" + p.id + ".json"); f << "garbage"; }
    tick(g);
    check(g.ctl->identity().source == PresetIdentity::Source::custom,
          "(m18) interrupted restore journal present: skipped");
    std::filesystem::remove(dir + "/.restore-journal");
    tick(g);
    check(g.ctl->identity().source == PresetIdentity::Source::unsaved && g.ctl->identity().detached_reason == "replaced",
          "(m18) file overwritten with garbage: replaced");
    Rig m(c, custom(p.id, "X", 0), 48000);
    ciayn::presets::StoreProbe* mp = nullptr;
    make(m, mp);
    std::filesystem::remove(dir + "/" + p.id + ".json");
    tick(m);
    check(m.ctl->identity().source == PresetIdentity::Source::unsaved && m.ctl->identity().detached_reason == "missing",
          "(m18) deleted: missing (M17 behaviour kept)");

    // A directory created after the engine started (path-based probe):
    // absent -> no verdict; once created, a replaced preset is detected.
    {
        const std::string later = std::string(tmpl) + "/later";
        ciayn::presets::PresetStore ls;
        static_cast<void>(ls.open(later, true));
        ciayn::presets::Preset lp;
        static_cast<void>(ls.create("Late", "", c, {}, 0, lp));
        // A directory that does not exist: nothing is judged.
        Rig a(c, custom(lp.id, "Late", lp.revision), 48000);
        a.ctl->set_preset_probe(ciayn::presets::make_store_probe(Fd(), std::string(tmpl) + "/absent"));
        tick(a);
        check(a.ctl->identity().source == PresetIdentity::Source::custom,
              "(m18) path probe, directory absent: no verdict (as M17 without a directory)");
        Rig b(c, custom(lp.id, "Late", lp.revision), 48000);
        b.ctl->set_preset_probe(ciayn::presets::make_store_probe(Fd(), later));
        tick(b);
        check(b.ctl->identity().source == PresetIdentity::Source::custom, "(m18) path probe: opened lazily, unchanged");
        ChainConfig later_values = c;
        later_values.limiter.ceiling_db = -9.0;
        ciayn::presets::Preset lq;
        static_cast<void>(ls.update(lp.id, lp.revision, later_values, lq));
        tick(b);
        check(b.ctl->identity().source == PresetIdentity::Source::unsaved && b.ctl->identity().detached_reason == "replaced"
                  && same_config(b.ctl->desired(), c),
              "(m18) path probe (directory created after start): replaced detected, values kept");
        check(ciayn::presets::make_store_probe(Fd(), "") == nullptr, "(m18) no directory and no path: no probe");
    }
    std::filesystem::remove_all(tmpl);
}

// Factory loads keep their M15 behaviour.
void factory_loads()
{
    Rig r;
    const RequestOutcome no = r.ctl->load_preset(Preset::demo, false);
    check(!no.ok && no.code == "requires_reconfigure", "load_preset demo without allow: requires_reconfigure");
    const RequestOutcome yes = r.ctl->load_preset(Preset::demo, true);
    check(yes.ok && r.wait(yes.ticket, true) && r.t(yes.ticket).state == TicketState::applied
              && r.ctl->preset_name() == "demo" && r.ctl->identity().source == PresetIdentity::Source::factory
              && !r.ctl->preset_modified() && same_config(r.ctl->desired(), factory(Preset::demo)),
          "load_preset demo: applied, identity factory demo");
}

// (l) No allocation or lock on the audio thread while applying a composite.
void rt_safety()
{
    if (!ciayn::test::rt_guard_active()) {
        check(true, "(l) rt_guard inactive (sanitizer build): skipped");
        return;
    }
    Rig r;
    ChainConfig c = r.ctl->desired();
    c.equalizer.bands = {{3000.0, -4.0, 1.0}, {150.0, 3.0, 1.0}};
    c.limiter.ceiling_db = -4.0;
    c.surround.width = 0.7;
    c.reverb.wet = 0.2;
    const auto before = ciayn::test::rt_violations();
    const auto id = r.load(c);
    check(r.wait(id, true) && r.t(id).state == TicketState::applied && ciayn::test::rt_violations() == before,
          "(l) composite applied with 0 RT allocations / locks");
}

// (m) Worst-case request size.
void request_size()
{
    ChainConfig c = factory(Preset::demo);
    c.equalizer.bands.clear();
    for (int i = 0; i < 32; ++i)
        c.equalizer.bands.push_back({20.123456789012345 * std::pow(1.2345678901234567, i),
                                     -11.987654321098765 + 0.1 * i / 3.0, 0.123456789012345 + i * 0.0123456789});
    json::Value req = json::Value::object();
    req.set("id", 4294967295.0);
    req.set("cmd", "load_config");
    req.set("parameters", config_json(c));
    json::Value label = json::Value::object();
    label.set("source", "custom");
    label.set("id", "0123456789abcdef0123456789abcdef");
    label.set("name", std::string(64 * 4, 'x'));   // 64 four-byte characters
    label.set("revision", 4294967295.0);
    req.set("label", std::move(label));
    req.set("allow_reconfigure", true);
    const std::size_t n = req.dump().size();
    check(n < 16 * 1024, ("(m) worst-case load_config request: " + std::to_string(n) + " bytes < 16 KiB").c_str());
}

} // namespace

int main()
{
    validation();
    live_only();
    composite();
    composite_design_failure();
    reconfigure();
    suspended();
    superseded();
    not_prepared();
    adopt_and_modified();
    startup();
    detach();
    probe_self_check();
    factory_loads();
    rt_safety();
    request_size();
    return ciayn::test::finish("load_config");
}
