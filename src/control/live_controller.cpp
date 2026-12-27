// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/param_json.hpp>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>

namespace ciayn::control {

using namespace ciayn::dsp;
using backend::ControlCommand;
using backend::ReconfigureResult;
using backend::ServiceResult;

const char* to_string(PresetIdentity::Source s) noexcept
{
    switch (s) {
    case PresetIdentity::Source::factory: return "factory";
    case PresetIdentity::Source::custom:  return "custom";
    case PresetIdentity::Source::unsaved: return "unsaved";
    }
    return "unknown";
}

const char* to_string(TicketState s) noexcept
{
    switch (s) {
    case TicketState::pending:    return "pending";
    case TicketState::applied:    return "applied";
    case TicketState::superseded: return "superseded";
    case TicketState::rejected:   return "rejected";
    case TicketState::cancelled:  return "cancelled";
    }
    return "unknown";
}

namespace {

bool is_eq_design(ParamId id) noexcept
{
    return id == ParamId::eq_bands || id == ParamId::eq_kaiser_beta;
}

} // namespace

LiveController::LiveController(backend::StereoBridge& bridge, backend::Preset preset,
                               ControllerOptions options)
    : LiveController(bridge, PresetIdentity::factory(backend::to_string(preset)), std::move(options))
{
}

LiveController::LiveController(backend::StereoBridge& bridge, PresetIdentity identity,
                               ControllerOptions options)
    : bridge_(bridge)
    , options_(std::move(options))
    , desired_(ChainConfig::from(bridge.chain()))
    , identity_(std::move(identity))
    , loaded_(desired_)
{
    eq_live_ = designer_.start(options_.inject_worker_start_failure);
    eq_effective_ = desired_.equalizer;
    last_callback_change_ = Clock::now();
}

LiveController::~LiveController()
{
    designer_.stop();
}

bool LiveController::preset_modified() const
{
    if (identity_.source == PresetIdentity::Source::unsaved)
        return true;
    return !same_config(desired_, loaded_);
}

void LiveController::set_identity(const PresetIdentity& identity, const ChainConfig& loaded)
{
    identity_ = identity;
    loaded_ = loaded;
}

void LiveController::label_ticket(Ticket& t, const PresetIdentity& identity) const
{
    t.preset = identity.name;
    t.preset_source = to_string(identity.source);
    t.preset_id = identity.id;
}

ParamClass LiveController::effective_class(ParamId id) const noexcept
{
    if (is_eq_design(id) && !eq_live_)
        return ParamClass::reconfigure;
    return info(id).cls;
}

bool LiveController::param_pending(ParamId id)
{
    bool pending = false;
    tickets_.for_each_open([&](const Ticket& t) {
        for (const auto& w : t.writes)
            pending = pending || w.first == id;
    });
    return pending;
}

const Ticket* LiveController::ticket(std::uint64_t id, bool* expired)
{
    return tickets_.find(id, expired);
}

bool LiveController::busy() const
{
    return tickets_.open_count() != 0 || reconfigure_.has_value() || eq_latest_.has_value()
        || eq_designing_job_.has_value() || composite_.has_value();
}

LiveController::Diagnostics LiveController::diagnostics() const
{
    Diagnostics d = diag_;
    d.reconfigure_in_progress = reconfigure_.has_value();
    d.suspended = suspended_;
    if (!eq_live_)
        d.eq_state = "unavailable";
    else if (composite_)
        d.eq_state = composite_->stage == PendingComposite::Stage::ready ? "ready"
            : composite_->stage == PendingComposite::Stage::designing   ? "designing"
                                                                         : "waiting";
    else if (eq_latest_ && eq_latest_->stage == EqRequest::Stage::ready)
        d.eq_state = "ready";
    else if (eq_designing_job_)
        d.eq_state = "designing";
    else if (eq_latest_)
        d.eq_state = "waiting";
    else if (bridge_.chain().equalizer().is_prepared() && !bridge_.chain().equalizer().can_publish())
        d.eq_state = "crossfading";
    else
        d.eq_state = "idle";
    return d;
}

RequestOutcome LiveController::reject(const char* code, std::string message,
                                      std::vector<std::string> params)
{
    RequestOutcome o;
    o.ok = false;
    o.code = code;
    o.message = std::move(message);
    o.params = std::move(params);
    return o;
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

RequestOutcome LiveController::set_parameters(const std::vector<Change>& changes,
                                              bool allow_reconfigure)
{
    if (shutting_down_)
        return reject("shutting_down", "the engine is shutting down");
    if (reconfigure_)
        return reject("reconfigure_in_progress",
                      "a reconfiguration is in progress; retry when it has finished");
    if (composite_)
        return reject("reconfigure_in_progress", "a preset is being applied; retry shortly");
    if (changes.empty())
        return reject("bad_request", "no changes");

    bool has_eq = false;
    bool has_other = false;
    for (std::size_t i = 0; i < changes.size(); ++i) {
        const ParamId id = changes[i].first;
        for (std::size_t j = 0; j < i; ++j)
            if (changes[j].first == id)
                return reject("bad_request", std::string("parameter given twice: ") + info(id).name);
        if (info(id).cls == ParamClass::read_only)
            return reject("invalid_value", std::string(info(id).name) + " is read-only", {info(id).name});
        (is_eq_design(id) ? has_eq : has_other) = true;
    }
    if (has_eq && has_other)
        return reject("bad_request", "equalizer changes must be sent alone");

    for (const auto& [id, value] : changes)
        if (std::string why = check_value(id, value); !why.empty())
            return reject("out_of_range", why, {info(id).name});

    ChainConfig candidate = desired_;
    for (const auto& [id, value] : changes)
        set_value(candidate, id, value);
    if (std::string why = check_config(candidate, bridge_.prepared_rate()); !why.empty()) {
        std::vector<std::string> names;
        for (const auto& c : changes)
            names.emplace_back(info(c.first).name);
        return reject("out_of_range", why, names);
    }

    std::vector<std::string> needs;
    for (const auto& [id, value] : changes)
        if (effective_class(id) == ParamClass::reconfigure && !(get_value(desired_, id) == value))
            needs.emplace_back(info(id).name);
    if (!needs.empty() && !allow_reconfigure)
        return reject("requires_reconfigure",
                      "these parameters need a short reconfiguration (audio gap); "
                      "send allow_reconfigure: true to accept it",
                      needs);

    std::vector<Change> writes = changes;
    if (!needs.empty())
        return accept_reconfigure(candidate, std::move(writes), TicketKind::reconfigure, nullptr);
    if (has_eq && eq_live_)
        return accept_eq(candidate, std::move(writes));
    return accept_live(candidate, std::move(writes), TicketKind::live, nullptr);
}

RequestOutcome LiveController::load_preset(backend::Preset preset, bool allow_reconfigure)
{
    if (shutting_down_)
        return reject("shutting_down", "the engine is shutting down");
    dsp::EffectChain scratch;
    if (!backend::apply_preset(scratch, preset))
        return reject("internal", "preset configuration rejected");
    return load_candidate(ChainConfig::from(scratch), PresetIdentity::factory(backend::to_string(preset)),
                          allow_reconfigure);
}

RequestOutcome LiveController::load_config(const ChainConfig& config, PresetIdentity identity,
                                           bool allow_reconfigure)
{
    if (identity.source == PresetIdentity::Source::factory)
        identity.source = PresetIdentity::Source::unsaved;   // only load_preset names factory presets
    if (identity.source == PresetIdentity::Source::unsaved) {
        identity.name = "unsaved";
        identity.id.clear();
        identity.revision = 0;
    }
    return load_candidate(config, identity, allow_reconfigure);
}

// One complete configuration, all or nothing (M17):
//   * nothing differs                       -> applied at once
//   * a reconfigure-class parameter differs -> one quiescent re-prepare of the
//     whole candidate (opt-in), full rollback on failure
//   * only live parameters differ           -> one batch, applied in one cycle
//   * the EQ (and live parameters) differ   -> staged: the EQ is designed
//     first, then the EQ switch and every live update go out as one batch;
//     a design failure changes nothing
RequestOutcome LiveController::load_candidate(const ChainConfig& candidate, const PresetIdentity& identity,
                                              bool allow_reconfigure)
{
    if (shutting_down_)
        return reject("shutting_down", "the engine is shutting down");
    if (reconfigure_)
        return reject("reconfigure_in_progress",
                      "a reconfiguration is in progress; retry when it has finished");
    if (composite_)
        return reject("reconfigure_in_progress", "a preset is being applied; retry shortly");
    if (std::string why = check_config(candidate, bridge_.prepared_rate()); !why.empty())
        return reject("out_of_range", why);

    std::vector<Change> writes;
    std::vector<std::string> needs;
    bool eq_differs = false;
    for (const ParamInfo& p : parameter_table()) {
        if (p.cls == ParamClass::read_only)
            continue;
        ParamValue v = get_value(candidate, p.id);
        if (get_value(desired_, p.id) == v)
            continue;
        if (effective_class(p.id) == ParamClass::reconfigure)
            needs.emplace_back(p.name);
        if (is_eq_design(p.id))
            eq_differs = true;
        writes.emplace_back(p.id, std::move(v));
    }
    // With a reconfiguration anyway, the EQ is designed by its prepare (and
    // listed, as in M15).
    if (eq_differs && !needs.empty()
        && std::find(needs.begin(), needs.end(), "equalizer.bands") == needs.end())
        needs.emplace_back("equalizer.bands");

    if (writes.empty()) {
        // Nothing differs: the running configuration already is the preset.
        Ticket& t = tickets_.create(TicketKind::preset);
        label_ticket(t, identity);
        set_identity(identity, desired_);
        t.latency_samples = bridge_.latency_samples();
        finish(t, TicketState::applied, Clock::now());
        RequestOutcome o;
        o.ok = true;
        o.ticket = t.id;
        return o;
    }
    if (!needs.empty() && !allow_reconfigure)
        return reject("requires_reconfigure",
                      "this preset changes parameters that need a short reconfiguration "
                      "(audio gap); send allow_reconfigure: true to accept it",
                      needs);
    if (!needs.empty())
        return accept_reconfigure(candidate, std::move(writes), TicketKind::preset, &identity);
    if (eq_differs && bridge_.prepared_rate() != 0)
        return accept_composite(candidate, std::move(writes), identity);
    return accept_live(candidate, std::move(writes), TicketKind::preset, &identity);
}

RequestOutcome LiveController::accept_reconfigure(const ChainConfig& candidate, std::vector<Change> writes,
                                                  TicketKind kind, const PresetIdentity* identity)
{
    PendingReconfigure pending;
    pending.previous = desired_;
    pending.previous_identity = identity_;
    pending.previous_loaded = loaded_;
    pending.started = Clock::now();

    Ticket& t = tickets_.create(kind);
    t.writes = std::move(writes);
    if (identity != nullptr)
        label_ticket(t, *identity);
    t.accept_seq = next_seq();
    bridge_.note_accepted(t.accept_seq);
    pending.ticket = t.id;
    const std::uint64_t id = t.id;

    desired_ = candidate;
    static_cast<void>(desired_.store(bridge_.chain()));
    if (identity != nullptr)
        set_identity(*identity, candidate);

    // Pending EQ designs are covered by the prepare (their bands are in the
    // configuration); drop them so they are not published afterwards.
    if (bridge_.prepared_rate() != 0) {
        reconfigure_ = std::move(pending);
        step_reconfigure(Clock::now());
    }
    // Otherwise the engine has never been prepared: the first prepare uses
    // the new configuration and acknowledges the ticket.
    RequestOutcome o;
    o.ok = true;
    o.ticket = id;
    return o;
}

RequestOutcome LiveController::accept_eq(const ChainConfig& candidate, std::vector<Change> writes)
{
    Ticket& t = tickets_.create(TicketKind::eq);
    t.writes = std::move(writes);
    t.accept_seq = next_seq();
    bridge_.note_accepted(t.accept_seq);
    const std::uint64_t id = t.id;

    desired_ = candidate;
    static_cast<void>(bridge_.chain().equalizer().set_config(desired_.equalizer));

    supersede_unpublished_eq(id);
    if (bridge_.prepared_rate() != 0) {
        EqRequest r;
        r.ticket = id;
        r.design = desired_.equalizer;
        eq_latest_ = std::move(r);
        step_eq();
    }
    RequestOutcome o;
    o.ok = true;
    o.ticket = id;
    return o;
}

RequestOutcome LiveController::accept_live(const ChainConfig& candidate, std::vector<Change> writes,
                                           TicketKind kind, const PresetIdentity* identity)
{
    const bool prepared = bridge_.prepared_rate() != 0;
    std::vector<LiveUpdate> updates = prepared ? live_updates(candidate, writes)
                                               : std::vector<LiveUpdate>{};
    if (prepared && updates.empty())
        updates.emplace_back();   // LiveTarget::none: acknowledgement marker only

    const ChainConfig previous = desired_;
    desired_ = candidate;
    static_cast<void>(desired_.store(bridge_.chain()));   // before pushing (§6)

    std::uint64_t last = 0;
    if (prepared) {
        std::vector<ControlCommand> cmds(updates.size());
        for (std::size_t i = 0; i < updates.size(); ++i) {
            cmds[i].seq = next_seq();
            cmds[i].update = updates[i];
        }
        last = cmds.back().seq;
        if (!push_with_compaction(cmds.data(), cmds.size())) {
            desired_ = previous;
            static_cast<void>(desired_.store(bridge_.chain()));
            ++diag_.busy_rejections;
            return reject("busy", "the command queue is full; retry shortly");
        }
    } else {
        last = next_seq();
        bridge_.note_accepted(last);   // covered by the first prepare
    }

    Ticket& t = tickets_.create(kind);
    t.writes = std::move(writes);
    if (identity != nullptr) {
        label_ticket(t, *identity);
        set_identity(*identity, candidate);
    }
    t.accept_seq = last;
    t.confirm_seq = prepared ? last : 0;

    RequestOutcome o;
    o.ok = true;
    o.ticket = t.id;
    return o;
}

RequestOutcome LiveController::accept_composite(const ChainConfig& candidate, std::vector<Change> writes,
                                                const PresetIdentity& identity)
{
    Ticket& t = tickets_.create(TicketKind::preset);
    t.writes = std::move(writes);
    label_ticket(t, identity);
    // accept_seq stays 0 until the batch is pushed: a prepare before that
    // (a graph rate change) uses the old configuration and must not count
    // as applying this preset.
    const std::uint64_t id = t.id;
    supersede_unpublished_eq(id);   // this preset sets the EQ
    PendingComposite c;
    c.ticket = id;
    c.candidate = candidate;
    c.identity = identity;
    composite_ = std::move(c);
    step_composite();
    RequestOutcome o;
    o.ok = true;
    o.ticket = id;
    return o;
}

void LiveController::step_composite()
{
    if (!composite_ || !eq_live_ || reconfigure_ || bridge_.prepared_rate() == 0)
        return;
    FirEqualizer& fir = bridge_.chain().equalizer();
    if (!fir.is_prepared())
        return;
    PendingComposite& c = *composite_;
    Ticket* t = tickets_.find(c.ticket);
    if (t == nullptr || t->terminal()) {
        drop_composite();
        return;
    }

    // 1. Design on the worker (no audio change).
    if (c.stage == PendingComposite::Stage::waiting && !eq_designing_job_ && designer_.idle()) {
        EqDesigner::Job job;
        job.job_id = next_job_id_++;
        job.epoch = eq_epoch_;
        job.config = c.candidate.equalizer;
        job.config.tap_count = fir.prepared_taps();
        job.sample_rate = bridge_.prepared_rate();
        job.expected_taps = fir.prepared_taps();
        if (designer_.submit(std::move(job))) {
            c.job_id = next_job_id_ - 1;
            c.stage = PendingComposite::Stage::designing;
            eq_designing_job_ = c.job_id;
        }
        return;
    }
    if (c.stage != PendingComposite::Stage::ready)
        return;

    // 2. Slot, then one batch: the EQ switch and every live update.
    if (c.slot < 0) {
        const int s = fir.find_free_slot();
        if (s >= 0 && fir.fill_slot(s, c.coefficients, c.candidate.equalizer)) {
            c.slot = s;
            c.coefficients.clear();
            c.coefficients.shrink_to_fit();
        }
    }
    if (c.slot < 0 || !fir.can_publish())
        return;

    const std::vector<LiveUpdate> updates = live_updates(c.candidate, t->writes);
    std::vector<ControlCommand> cmds(1 + updates.size());
    const ChainConfig previous = desired_;
    desired_ = c.candidate;
    static_cast<void>(desired_.store(bridge_.chain()));   // before pushing (§6)
    const std::uint32_t generation = fir.publish_slot(c.slot);   // READY -> PUBLISHED
    cmds[0].seq = next_seq();
    cmds[0].update.target = LiveTarget::eq_switch;
    cmds[0].update.v[0] = c.slot;
    cmds[0].update.v[1] = generation;
    for (std::size_t i = 0; i < updates.size(); ++i) {
        cmds[1 + i].seq = next_seq();
        cmds[1 + i].update = updates[i];
    }
    if (!push_with_compaction(cmds.data(), cmds.size())) {
        fir.unpublish_slot(c.slot);   // PUBLISHED -> READY; retried next tick
        desired_ = previous;
        static_cast<void>(desired_.store(bridge_.chain()));
        return;
    }
    t->accept_seq = cmds.back().seq;
    t->confirm_seq = cmds.back().seq;
    t->eq_slot = c.slot;
    t->eq_generation = generation;
    eq_effective_ = c.candidate.equalizer;
    eq_published_ticket_ = c.ticket;
    ++diag_.eq_publishes;
    set_identity(c.identity, c.candidate);
    composite_.reset();
}

void LiveController::drop_composite()
{
    if (!composite_)
        return;
    if (composite_->stage == PendingComposite::Stage::ready && composite_->slot >= 0)
        bridge_.chain().equalizer().release_slot(composite_->slot);   // READY -> FREE
    composite_.reset();   // a running design becomes stale
}

void LiveController::first_prepare_check()
{
    if (first_prepare_checked_)
        return;
    if (bridge_.prepared_rate() != 0) {
        first_prepare_checked_ = true;
        return;
    }
    const std::uint32_t rate = bridge_.observed_rate();
    if (rate == 0)
        return;
    first_prepare_checked_ = true;
    // Only the start-up configuration (no request has changed it yet).
    if (tickets_.issued() != 0)
        return;
    const std::string why = check_config(desired_, rate);
    if (why.empty())
        return;
    // Not valid at this graph rate (e.g. reverb damping >= 0.45 fs): start
    // with neutral instead of preparing into silence.
    dsp::EffectChain scratch;
    if (!backend::apply_preset(scratch, backend::Preset::neutral))
        return;
    const ChainConfig neutral = ChainConfig::from(scratch);
    const std::string what = identity_.source == PresetIdentity::Source::custom
        ? "custom preset '" + identity_.name + "'"
        : "preset " + identity_.name;
    desired_ = neutral;
    static_cast<void>(desired_.store(bridge_.chain()));
    eq_effective_ = desired_.equalizer;
    set_identity(PresetIdentity::factory("neutral"), neutral);
    startup_.present = true;
    startup_.loaded = "neutral";
    startup_.error = what + " is not valid at " + std::to_string(rate) + " Hz (" + why
        + "); started with neutral";
}

RequestOutcome LiveController::adopt_preset(PresetIdentity identity, const ChainConfig* parameters)
{
    if (shutting_down_)
        return reject("shutting_down", "the engine is shutting down");
    if (reconfigure_)
        return reject("reconfigure_in_progress",
                      "a reconfiguration is in progress; retry when it has finished");
    if (composite_)
        return reject("reconfigure_in_progress", "a preset is being applied; retry shortly");
    if (identity.source != PresetIdentity::Source::custom || identity.id.empty())
        return reject("bad_request", "only a custom preset can be adopted");
    if (parameters != nullptr) {
        const std::vector<ParamId> diff = differing_parameters(*parameters, desired_);
        if (!diff.empty()) {
            std::vector<std::string> names;
            for (ParamId id : diff)
                names.emplace_back(info(id).name);
            return reject("conflict", "the configured values changed; they no longer match the saved preset",
                          names);
        }
        set_identity(identity, desired_);
    } else {
        if (identity_.source != PresetIdentity::Source::custom || identity_.id != identity.id)
            return reject("conflict", "preset " + identity.id + " is not the active preset");
        identity_.name = identity.name;
        identity_.revision = identity.revision;
    }
    RequestOutcome o;
    o.ok = true;
    return o;
}

RequestOutcome LiveController::detach_preset(const std::string& id, const std::string& reason)
{
    if (shutting_down_)
        return reject("shutting_down", "the engine is shutting down");
    if (reconfigure_)
        return reject("reconfigure_in_progress",
                      "a reconfiguration is in progress; retry when it has finished");
    if (composite_)
        return reject("reconfigure_in_progress", "a preset is being applied; retry shortly");
    if (identity_.source == PresetIdentity::Source::unsaved && identity_.detached_id == id && !id.empty()) {
        // Already detached from it: idempotent. A client that deleted the
        // file can arrive after the once-a-second self-check noticed the
        // file gone ("missing"); the explicit "deleted" is the more precise
        // reason, so it replaces "missing" (only that one, identity only).
        if (reason == "deleted" && identity_.detached_reason == "missing")
            identity_.detached_reason = reason;
        RequestOutcome o;
        o.ok = true;
        return o;
    }
    if (identity_.source != PresetIdentity::Source::custom || identity_.id != id)
        return reject("conflict", "preset " + id + " is not the active preset");
    PresetIdentity u;
    u.source = PresetIdentity::Source::unsaved;
    u.name = "unsaved";
    u.detached_id = identity_.id;
    u.detached_name = identity_.name;
    u.detached_reason = reason;
    identity_ = std::move(u);
    RequestOutcome o;
    o.ok = true;
    return o;
}

void LiveController::check_active_preset(Clock::time_point now)
{
    if ((!preset_dir_.valid() && !probe_) || identity_.source != PresetIdentity::Source::custom || composite_
        || reconfigure_)
        return;
    if (now - last_preset_check_ < std::chrono::seconds(1))
        return;
    last_preset_check_ = now;
    if (probe_) {
        using V = ActivePresetProbe::Verdict;
        const ActivePresetProbe::Result r = probe_->check(identity_.id);
        switch (r.verdict) {
        case V::missing:
            static_cast<void>(detach_preset(identity_.id, "missing"));
            break;
        case V::invalid:
            static_cast<void>(detach_preset(identity_.id, "replaced"));
            break;
        case V::changed:
            if (same_config(r.config, loaded_)) {
                // Renamed (or re-saved unchanged) elsewhere.
                identity_.name = r.name;
                identity_.revision = r.revision;
            } else if (same_config(r.config, desired_)) {
                // The running values were saved into this preset elsewhere.
                identity_.name = r.name;
                identity_.revision = r.revision;
                loaded_ = desired_;
            } else {
                static_cast<void>(detach_preset(identity_.id, "replaced"));
            }
            break;
        case V::unchanged:
        case V::busy:
        case V::unknown:
            break;
        }
        return;
    }
    struct stat st {};
    const std::string name = identity_.id + ".json";
    if (::fstatat(preset_dir_.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT)
        static_cast<void>(detach_preset(identity_.id, "missing"));
}

bool LiveController::push_with_compaction(const ControlCommand* cmds, std::size_t n)
{
    if (bridge_.push_batch(cmds, n))
        return true;
    // Queue full. Only a suspended graph (no callbacks) can fill it; compact
    // under quiescence (§4.4). An active graph drains 64 commands per cycle.
    if (suspended_ && bridge_.compact()) {
        ++diag_.compactions;
        return bridge_.push_batch(cmds, n);
    }
    return false;
}

std::vector<LiveUpdate> LiveController::live_updates(const ChainConfig& c,
                                                     const std::vector<Change>& writes) const
{
    const std::uint32_t fs = bridge_.prepared_rate();
    bool limiter_ceiling = false, limiter_release = false, width = false, depth = false;
    bool limiter_output = false, surround_extra = false;
    bool boosts = false, detector = false, mix = false, decay = false;
    std::array<bool, effect_stage_count> switches{};
    for (const auto& [id, value] : writes) {
        static_cast<void>(value);
        switch (id) {
        case ParamId::limiter_ceiling:        limiter_ceiling = true; break;
        case ParamId::limiter_release:        limiter_release = true; break;
        case ParamId::surround_width:         width = true; break;
        case ParamId::limiter_output_gain:
        case ParamId::limiter_output_pan:     limiter_output = true; break;
        case ParamId::surround_delay:
        case ParamId::surround_reverse:
        case ParamId::surround_mix:
        case ParamId::surround_lp_cutoff:     surround_extra = true; break;
        case ParamId::surround_depth:         depth = true; break;
        case ParamId::clarity_intensity:
        case ParamId::clarity_presence_boost:
        case ParamId::clarity_detail_boost:   boosts = true; break;
        case ParamId::clarity_sensitivity:
        case ParamId::clarity_attack:
        case ParamId::clarity_release:        detector = true; break;
        case ParamId::reverb_wet:
        case ParamId::reverb_dry:
        case ParamId::reverb_width:           mix = true; break;
        case ParamId::reverb_decay:
        case ParamId::reverb_damping:         decay = true; break;
        case ParamId::eq_enabled:
        case ParamId::clarity_enabled:
        case ParamId::surround_enabled:
        case ParamId::reverb_enabled:
        case ParamId::limiter_enabled:
            switches[static_cast<std::size_t>(*enabled_stage(id))] = true;
            break;
        default:                              break;   // reconfigure-class no-ops, EQ
        }
    }
    std::vector<LiveUpdate> out;
    auto add = [&out](LiveTarget t) -> LiveUpdate& {
        out.emplace_back();
        out.back().target = t;
        return out.back();
    };
    if (limiter_ceiling)
        add(LiveTarget::limiter_ceiling).v[0] = MasterLimiter::ceiling_linear_for(c.limiter.ceiling_db);
    if (limiter_release)
        add(LiveTarget::limiter_release).v[0] = MasterLimiter::release_alpha_for(c.limiter.release_ms, fs);
    if (limiter_output) {
        LiveUpdate& u = add(LiveTarget::limiter_output);
        MasterLimiter::output_factors_for(c.limiter.output_gain_db, c.limiter.output_pan, u.v[0], u.v[1]);
    }
    if (width)
        add(LiveTarget::surround_width).v[0] = c.surround.width;
    if (surround_extra) {
        LiveUpdate& u = add(LiveTarget::surround_extra);
        u.v[0] = c.surround.delay_ms;
        u.v[1] = c.surround.reverse ? 1.0 : 0.0;
        u.v[2] = c.surround.mix;
        u.v[3] = c.surround.lp_cutoff_hz;
    }
    if (depth) {
        LiveUpdate& u = add(LiveTarget::surround_depth);
        u.v[0] = c.surround.depth;
        std::array<double, DifferentialSurround::section_count> co{};
        std::array<double, DifferentialSurround::section_count> hz{};
        DifferentialSurround::coefficients_for(c.surround.depth, fs, co, hz);
        for (std::size_t k = 0; k < co.size(); ++k)
            u.v[1 + k] = co[k];
    }
    if (boosts) {
        LiveUpdate& u = add(LiveTarget::clarity_boosts);
        u.v[0] = ClarityEnhancer::boost_max_for(c.clarity.intensity, c.clarity.presence_boost_db);
        u.v[1] = ClarityEnhancer::boost_max_for(c.clarity.intensity, c.clarity.detail_boost_db);
    }
    if (detector) {
        LiveUpdate& u = add(LiveTarget::clarity_detector);
        u.v[0] = ClarityEnhancer::threshold_for(c.clarity.masking_sensitivity);
        u.v[1] = ClarityEnhancer::time_coef_for(c.clarity.attack_ms, fs);
        u.v[2] = ClarityEnhancer::time_coef_for(c.clarity.release_ms, fs);
    }
    if (mix) {
        LiveUpdate& u = add(LiveTarget::reverb_mix);
        u.v[0] = c.reverb.wet;
        u.v[1] = c.reverb.dry;
        u.v[2] = c.reverb.stereo_width;
    }
    if (decay) {
        LiveUpdate& u = add(LiveTarget::reverb_decay);
        std::array<double, StereoReverb::line_count> g{};
        std::array<double, StereoReverb::line_count> a{};
        StereoReverb::feedback_for(bridge_.chain().reverb().delay_lengths(), c.reverb.decay_time_seconds,
                                   c.reverb.damping_frequency_hz, fs, g, a);
        for (std::size_t i = 0; i < g.size(); ++i) {
            u.v[i] = g[i];
            u.v[g.size() + i] = a[i];
        }
    }
    // Switches last: an effect switched on starts from the values above.
    for (std::size_t i = 0; i < switches.size(); ++i) {
        if (!switches[i])
            continue;
        LiveUpdate& u = add(LiveTarget::stage_enable);
        u.v[0] = static_cast<double>(i);
        u.v[1] = c.enabled[i] ? 1.0 : 0.0;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Housekeeping
// ---------------------------------------------------------------------------

void LiveController::track_suspension(Clock::time_point now)
{
    const std::uint64_t callbacks = bridge_.counters().callbacks.load(std::memory_order_relaxed);
    if (callbacks != last_callbacks_) {
        last_callbacks_ = callbacks;
        last_callback_change_ = now;
    }
    suspended_ = now - last_callback_change_ >= options_.suspended_after;
}

LiveController::TickReport LiveController::tick(Clock::time_point now)
{
    TickReport report;
    track_suspension(now);
    if (!shutting_down_) {
        // Prepare marker: if service() prepares, prepared_through_seq_ is a
        // fresh seq above anything the audio thread has confirmed, so its
        // acknowledgement is always observable as a step.
        bridge_.note_accepted(next_seq());
        first_prepare_check();
        report.service = bridge_.service();
        if (report.service == ServiceResult::prepared) {
            after_prepare(bridge_.prepared_through_seq());
            report.prepared = true;
        } else if (report.service == ServiceResult::prepare_failed) {
            cancel_all("engine_not_ready", true);
        }
        step_reconfigure(now);
        step_eq();
        step_composite();
    }
    if (reprepared_) {
        report.prepared = true;
        reprepared_ = false;
    }
    resolve(now);
    return report;
}

void LiveController::step_reconfigure(Clock::time_point now)
{
    if (!reconfigure_)
        return;
    PendingReconfigure& pr = *reconfigure_;
    if (!pr.started_quiescence) {
        pr.started_quiescence = true;
        pr.started = now;
    }
    bridge_.note_accepted(next_seq());   // prepare marker (see tick())

    std::string failure;
    const ReconfigureResult r = bridge_.reconfigure([this, &pr, &failure] {
        const dsp::EffectChain& chain = bridge_.chain();
        if (chain.last_error() == ChainError::stage_failed) {
            const StageStatus st = chain.status(chain.failed_stage());
            failure = std::string(st.name) + ": " + st.error;
        } else {
            failure = "prepare failed";
        }
        // Roll the desired configuration back (it already holds every
        // earlier live change).
        desired_ = pr.previous;
        static_cast<void>(desired_.store(bridge_.chain()));
        identity_ = pr.previous_identity;
        loaded_ = pr.previous_loaded;
    });

    const auto elapsed_ms = [&] {
        return std::chrono::duration<double, std::milli>(Clock::now() - pr.started).count();
    };
    switch (r) {
    case ReconfigureResult::waiting:
        return;
    case ReconfigureResult::prepared:
        diag_.last_reconfigure_ms = elapsed_ms();
        ++diag_.reconfigures;
        reprepared_ = true;
        reconfigure_.reset();
        after_prepare(bridge_.prepared_through_seq());
        return;
    case ReconfigureResult::restored: {
        diag_.last_reconfigure_ms = elapsed_ms();
        ++diag_.reconfigure_failures;
        reprepared_ = true;
        if (Ticket* t = tickets_.find(pr.ticket); t != nullptr && !t->terminal()) {
            t->error_code = "reconfigure_failed";
            t->error_message = "prepare failed (" + failure
                + "); the previous configuration was restored";
            finish(*t, TicketState::rejected, now);
        }
        reconfigure_.reset();
        after_prepare(bridge_.prepared_through_seq());
        return;
    }
    case ReconfigureResult::failed: {
        ++diag_.reconfigure_failures;
        diag_.engine_failed = true;
        reprepared_ = true;
        const std::uint64_t id = pr.ticket;
        reconfigure_.reset();
        if (Ticket* t = tickets_.find(id); t != nullptr && !t->terminal()) {
            t->reason = "engine_failed";
            t->values_remain_configured = false;
            finish(*t, TicketState::cancelled, now);
        }
        cancel_all("engine_failed", true);
        return;
    }
    case ReconfigureResult::deferred:
        reconfigure_.reset();   // the first prepare uses (and acknowledges) it
        return;
    case ReconfigureResult::stopped: {
        const std::uint64_t id = pr.ticket;
        reconfigure_.reset();
        if (Ticket* t = tickets_.find(id); t != nullptr && !t->terminal()) {
            t->reason = "shutting_down";
            finish(*t, TicketState::cancelled, now);
        }
        return;
    }
    }
}

void LiveController::after_prepare(std::uint64_t prepared_through)
{
    diag_.engine_failed = false;
    prepare_marks_.push_back(prepared_through);
    // prepare() reset every FIR slot and designed the EQ from the desired
    // configuration: in-flight designs are stale, unpublished requests are
    // covered by this prepare (their accept_seq <= prepared_through).
    ++eq_epoch_;
    eq_latest_.reset();
    eq_published_ticket_.reset();
    eq_effective_ = desired_.equalizer;
    // A staged preset is designed again for the new preparation (its slot
    // was reset; its old design is stale).
    if (composite_) {
        composite_->stage = PendingComposite::Stage::waiting;
        composite_->slot = -1;
        composite_->coefficients.clear();
    }
}

void LiveController::supersede_unpublished_eq(std::uint64_t by_ticket)
{
    if (!eq_latest_)
        return;
    if (eq_latest_->stage == EqRequest::Stage::ready && eq_latest_->slot >= 0)
        bridge_.chain().equalizer().release_slot(eq_latest_->slot);   // READY -> FREE
    if (Ticket* t = tickets_.find(eq_latest_->ticket); t != nullptr && !t->terminal()) {
        t->superseded_by = {by_ticket};
        for (const auto& w : t->writes)
            t->params_superseded.push_back(w.first);
        finish(*t, TicketState::superseded, Clock::now());
    }
    eq_latest_.reset();   // a running design (if any) becomes stale
}

void LiveController::step_eq()
{
    if (!eq_live_)
        return;
    FirEqualizer& fir = bridge_.chain().equalizer();

    // 1. A finished design.
    if (std::optional<EqDesigner::Result> r = designer_.poll()) {
        eq_designing_job_.reset();
        diag_.last_design_ms = r->design_ms;
        ++diag_.designs;
        const bool for_composite = composite_ && composite_->stage == PendingComposite::Stage::designing
            && composite_->job_id == r->job_id && r->epoch == eq_epoch_;
        const bool current = eq_latest_ && eq_latest_->stage == EqRequest::Stage::designing
            && eq_latest_->job_id == r->job_id && r->epoch == eq_epoch_;
        if (for_composite) {
            if (!r->ok) {
                ++diag_.design_failures;
                // Nothing was published or stored: the whole preset is
                // rejected and every value stays as it was.
                if (Ticket* t = tickets_.find(composite_->ticket); t != nullptr && !t->terminal()) {
                    t->error_code = "design_failed";
                    t->error_message = r->error + "; the preset was not applied (nothing changed)";
                    finish(*t, TicketState::rejected, Clock::now());
                }
                composite_.reset();
            } else {
                composite_->coefficients = std::move(r->coefficients);
                composite_->stage = PendingComposite::Stage::ready;
            }
        } else if (!current) {
            ++diag_.stale_designs;   // superseded or older epoch: discard (ticket already terminal)
        } else if (!r->ok) {
            ++diag_.design_failures;
            // §5.1: reject, roll the desired EQ back to the design in audio
            // processing; nothing was published, audio is unaffected.
            desired_.equalizer.bands = eq_effective_.bands;
            desired_.equalizer.kaiser_beta = eq_effective_.kaiser_beta;
            static_cast<void>(fir.set_config(desired_.equalizer));
            if (Ticket* t = tickets_.find(eq_latest_->ticket); t != nullptr && !t->terminal()) {
                t->error_code = "design_failed";
                t->error_message = r->error + "; the equalizer keeps its previous design";
                finish(*t, TicketState::rejected, Clock::now());
            }
            eq_latest_.reset();
        } else {
            eq_latest_->coefficients = std::move(r->coefficients);
            eq_latest_->stage = EqRequest::Stage::ready;
        }
    }

    // Nothing is published while a reconfiguration is pending: its prepare
    // resets every slot and covers the request anyway.
    if (reconfigure_ || bridge_.prepared_rate() == 0 || !fir.is_prepared())
        return;

    // 2. Copy into a free slot, then publish (one publication at a time).
    if (eq_latest_ && eq_latest_->stage == EqRequest::Stage::ready) {
        EqRequest& req = *eq_latest_;
        if (req.slot < 0) {
            const int s = fir.find_free_slot();
            if (s >= 0 && fir.fill_slot(s, req.coefficients, req.design)) {
                req.slot = s;
                req.coefficients.clear();
                req.coefficients.shrink_to_fit();
            }
        }
        if (req.slot >= 0 && fir.can_publish()) {
            ControlCommand cmd;
            cmd.seq = next_seq();
            const std::uint32_t generation = fir.publish_slot(req.slot);   // READY -> PUBLISHED
            cmd.update.target = LiveTarget::eq_switch;
            cmd.update.v[0] = req.slot;
            cmd.update.v[1] = generation;
            if (push_with_compaction(&cmd, 1)) {
                if (Ticket* t = tickets_.find(req.ticket); t != nullptr) {
                    t->confirm_seq = cmd.seq;
                    t->eq_slot = req.slot;
                    t->eq_generation = generation;
                }
                eq_effective_ = req.design;
                eq_published_ticket_ = req.ticket;
                ++diag_.eq_publishes;
                eq_latest_.reset();
            } else {
                fir.unpublish_slot(req.slot);   // PUBLISHED -> READY; retried next tick
            }
        }
    }

    // 3. Start the newest waiting request when the worker is free.
    if (eq_latest_ && eq_latest_->stage == EqRequest::Stage::waiting && !eq_designing_job_
        && designer_.idle()) {
        EqDesigner::Job job;
        job.job_id = next_job_id_++;
        job.epoch = eq_epoch_;
        job.config = eq_latest_->design;
        job.config.tap_count = fir.prepared_taps();
        job.sample_rate = bridge_.prepared_rate();
        job.expected_taps = fir.prepared_taps();
        if (designer_.submit(std::move(job))) {
            eq_latest_->job_id = next_job_id_ - 1;
            eq_latest_->stage = EqRequest::Stage::designing;
            eq_designing_job_ = eq_latest_->job_id;
        }
    }
}

void LiveController::resolve(Clock::time_point now)
{
    const std::uint64_t applied = bridge_.applied_seq();
    if (applied <= last_applied_)
        return;

    std::uint64_t covered = 0;
    std::erase_if(prepare_marks_, [&](std::uint64_t p) {
        if (p <= applied) {
            covered = std::max(covered, p);
            return true;
        }
        return false;
    });

    std::vector<Ticket*> members;
    tickets_.for_each_open([&](Ticket& t) {
        const bool confirmed = t.confirm_seq != 0 && t.confirm_seq <= applied;
        const bool prepared = covered != 0 && t.accept_seq != 0 && t.accept_seq <= covered;
        if (confirmed || prepared)
            members.push_back(&t);
    });
    resolve_step(members, now);
    last_applied_ = applied;
}

void LiveController::resolve_step(std::vector<Ticket*>& members, Clock::time_point now)
{
    std::sort(members.begin(), members.end(),
              [](const Ticket* a, const Ticket* b) { return a->accept_seq < b->accept_seq; });
    std::map<std::uint8_t, Ticket*> credited;   // credit key -> last writer in this step
    for (Ticket* t : members)
        for (const auto& w : t->writes)
            credited[static_cast<std::uint8_t>(credit_key(w.first))] = t;

    for (Ticket* t : members) {
        bool all = true;
        for (const auto& w : t->writes) {
            Ticket* winner = credited[static_cast<std::uint8_t>(credit_key(w.first))];
            if (winner == t) {
                t->params_applied.push_back(w.first);
            } else {
                all = false;
                t->params_superseded.push_back(w.first);
                if (std::find(t->superseded_by.begin(), t->superseded_by.end(), winner->id)
                    == t->superseded_by.end())
                    t->superseded_by.push_back(winner->id);
            }
        }
        if (all) {
            t->params_applied.clear();
            t->latency_samples = bridge_.latency_samples();
            finish(*t, TicketState::applied, now);
        } else {
            finish(*t, TicketState::superseded, now);
        }
    }
}

void LiveController::finish(Ticket& t, TicketState state, Clock::time_point now)
{
    if (t.terminal())
        return;   // a terminal state never changes
    t.state = state;
    t.resolved = now;
}

void LiveController::cancel_all(const char* reason, bool values_remain, std::uint64_t except)
{
    const Clock::time_point now = Clock::now();
    tickets_.for_each_open([&](Ticket& t) {
        if (t.id == except)
            return;
        t.reason = reason;
        t.values_remain_configured = values_remain;
        if (composite_ && composite_->ticket == t.id)
            t.values_remain_configured = false;   // a staged preset was never configured
        finish(t, TicketState::cancelled, now);
    });
    if (composite_) {
        const Ticket* t = tickets_.find(composite_->ticket);
        if (t == nullptr || t->terminal())
            drop_composite();
    }
    if (std::string(reason) != "engine_not_ready")
        return;
    // The open requests stay in the configuration and are used at the next
    // successful prepare; nothing more to publish now.
    eq_latest_.reset();
}

void LiveController::shutdown()
{
    if (shutting_down_)
        return;
    shutting_down_ = true;
    ++eq_epoch_;
    designer_.stop();   // waits for a design in progress; its result is discarded
    eq_latest_.reset();
    eq_designing_job_.reset();
    reconfigure_.reset();
    cancel_all("shutting_down", false);
    composite_.reset();
}

} // namespace ciayn::control
