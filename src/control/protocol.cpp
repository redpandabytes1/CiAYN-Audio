// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/protocol.hpp>
#include <ciayn/control/param_json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <random>

#ifndef CIAYN_ENGINE_VERSION
#define CIAYN_ENGINE_VERSION "unknown"
#endif

namespace ciayn::control {

namespace {

using Failure = ParamError;

json::Value names(const std::vector<std::string>& v)
{
    json::Value a = json::Value::array();
    for (const auto& s : v)
        a.push(s);
    return a;
}

// Only the listed members are allowed in the request object.
std::optional<Failure> allowed(const json::Value& req, std::initializer_list<const char*> extra)
{
    for (const auto& [k, v] : req.members()) {
        static_cast<void>(v);
        if (k == "v" || k == "id" || k == "cmd")
            continue;
        bool known = false;
        for (const char* e : extra)
            known = known || k == e;
        if (!known)
            return Failure{"bad_request", "unknown member: " + k, {}};
    }
    return std::nullopt;
}

std::optional<Failure> optional_bool(const json::Value& req, const char* key, bool& out)
{
    out = false;
    if (const json::Value* v = req.find(key)) {
        if (!v->is_bool())
            return Failure{"bad_request", std::string(key) + " must be a boolean", {}};
        out = v->as_bool();
    }
    return std::nullopt;
}

bool valid_preset_id(const std::string& s)
{
    return s.size() == 32
        && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// label: {"source":"custom","id":<32 hex>,"name":<string>,"revision":<int>}
// or {"source":"unsaved"}. Display information only (M17).
std::optional<Failure> parse_label(const json::Value* v, bool require_custom, PresetIdentity& out)
{
    out = PresetIdentity{};
    out.source = PresetIdentity::Source::unsaved;
    out.name = "unsaved";
    if (v == nullptr) {
        if (require_custom)
            return Failure{"bad_request", "label is required", {}};
        return std::nullopt;
    }
    if (!v->is_object())
        return Failure{"bad_request", "label must be an object", {}};
    for (const auto& [k, x] : v->members()) {
        static_cast<void>(x);
        if (k != "source" && k != "id" && k != "name" && k != "revision")
            return Failure{"bad_request", "unknown label member: " + k, {}};
    }
    const json::Value* src = v->find("source");
    if (src == nullptr || !src->is_string())
        return Failure{"bad_request", "label.source must be \"custom\" or \"unsaved\"", {}};
    if (src->as_string() == "unsaved" && !require_custom) {
        if (v->members().size() != 1)
            return Failure{"bad_request", "an unsaved label has no id, name or revision", {}};
        return std::nullopt;
    }
    if (src->as_string() != "custom")
        return Failure{"bad_request",
                       require_custom ? "label.source must be \"custom\"" : "label.source must be \"custom\" or \"unsaved\"",
                       {}};
    const json::Value* pid = v->find("id");
    const json::Value* name = v->find("name");
    const json::Value* rev = v->find("revision");
    if (pid == nullptr || !pid->is_string() || !valid_preset_id(pid->as_string()))
        return Failure{"bad_request", "label.id must be 32 lowercase hexadecimal characters", {}};
    if (name == nullptr || !name->is_string() || name->as_string().empty() || name->as_string().size() > 256)
        return Failure{"bad_request", "label.name must be a non-empty string (at most 256 bytes)", {}};
    for (unsigned char c : name->as_string())
        if (c < 0x20 || c == 0x7f)
            return Failure{"bad_request", "label.name contains a control character", {}};
    if (rev == nullptr || !rev->is_number() || rev->as_number() < 1 || rev->as_number() > 9.0e15
        || rev->as_number() != std::floor(rev->as_number()))
        return Failure{"bad_request", "label.revision must be a positive integer", {}};
    out = PresetIdentity::custom(pid->as_string(), name->as_string(), static_cast<std::uint64_t>(rev->as_number()));
    return std::nullopt;
}

} // namespace

std::string ok_response(const json::Value& id, json::Value result)
{
    json::Value r = json::Value::object();
    r.set("v", protocol_version);
    r.set("id", id);
    r.set("ok", true);
    r.set("result", std::move(result));
    return r.dump();
}

std::string error_response(const json::Value& id, const std::string& code, const std::string& message,
                           const std::vector<std::string>& params)
{
    json::Value e = json::Value::object();
    e.set("code", code);
    e.set("message", message);
    if (!params.empty())
        e.set("params", names(params));
    json::Value r = json::Value::object();
    r.set("v", protocol_version);
    r.set("id", id);
    r.set("ok", false);
    r.set("error", std::move(e));
    return r.dump();
}

Protocol::Protocol(LiveController& controller, ProtocolOptions options)
    : ctl_(controller)
    , options_(std::move(options))
{
    // std::random_device reads getrandom()/urandom on Linux (control
    // thread, at startup).
    std::random_device rd;
    static constexpr char hex[] = "0123456789abcdef";
    for (int i = 0; i < 4; ++i) {
        std::uint32_t w = rd();
        for (int k = 0; k < 8; ++k) {
            instance_id_ += hex[w & 0xFU];
            w >>= 4U;
        }
    }
}

json::Value Protocol::ticket_object(std::uint64_t id)
{
    json::Value o = json::Value::object();
    o.set("ticket", id);
    bool expired = false;
    const Ticket* t = ctl_.ticket(id, &expired);
    if (t == nullptr) {
        o.set("state", expired ? "expired" : "unknown");
        return o;
    }
    o.set("state", to_string(t->state));
    switch (t->kind) {
    case TicketKind::live:        o.set("kind", "live"); break;
    case TicketKind::eq:          o.set("kind", "equalizer"); break;
    case TicketKind::reconfigure: o.set("kind", "reconfigure"); break;
    case TicketKind::preset:      o.set("kind", "preset"); break;
    }
    if (!t->preset.empty())
        o.set("preset", t->preset);
    if (!t->preset_source.empty())
        o.set("preset_source", t->preset_source);
    if (!t->preset_id.empty())
        o.set("preset_id", t->preset_id);
    auto param_names = [](const std::vector<ParamId>& ids) {
        json::Value a = json::Value::array();
        for (ParamId p : ids)
            a.push(info(p).name);
        return a;
    };
    switch (t->state) {
    case TicketState::pending:
        break;
    case TicketState::applied: {
        json::Value values = json::Value::object();
        for (const auto& [p, v] : t->writes)
            values.set(info(p).name, value_json(p, v));
        o.set("values", std::move(values));
        o.set("latency_samples", t->latency_samples);
        break;
    }
    case TicketState::superseded: {
        json::Value by = json::Value::array();
        for (std::uint64_t b : t->superseded_by)
            by.push(b);
        o.set("superseded_by", std::move(by));
        o.set("params_superseded", param_names(t->params_superseded));
        o.set("params_applied", param_names(t->params_applied));
        break;
    }
    case TicketState::rejected: {
        json::Value e = json::Value::object();
        e.set("code", t->error_code);
        e.set("message", t->error_message);
        o.set("error", std::move(e));
        break;
    }
    case TicketState::cancelled:
        o.set("reason", t->reason);
        o.set("values_remain_configured", t->values_remain_configured);
        break;
    }
    return o;
}

json::Value Protocol::hello() const
{
    json::Value r = json::Value::object();
    r.set("protocol", protocol_version);
    r.set("engine", "ciayn-audio");
    r.set("version", CIAYN_ENGINE_VERSION);
    r.set("mode", ctl_.mode());
    r.set("instance_id", instance_id_);
    json::Value caps = json::Value::object();
    caps.set("eq_live", ctl_.eq_live());
    caps.set("max_batch", static_cast<std::uint64_t>(backend::max_batch));
    caps.set("response_wait_ms", static_cast<std::uint64_t>(options_.response_wait.count()));
    caps.set("ticket_history", static_cast<std::uint64_t>(TicketStore::capacity));
    json::Value cmds = json::Value::array();
    for (const char* c : {"hello", "get_status", "get_parameters", "set_parameters", "load_preset", "get_ticket",
                          "load_config", "adopt_preset", "detach_preset"})
        cmds.push(c);
    for (const auto& c : options_.extra_commands)
        cmds.push(c);
    caps.set("commands", std::move(cmds));
    json::Value presets = json::Value::array();
    presets.push("neutral");
    presets.push("demo");
    caps.set("presets", std::move(presets));
    // M17 (additive): complete-configuration loads and preset identity.
    caps.set("load_config", true);
    caps.set("adopt_preset", true);
    caps.set("detach_preset", true);
    caps.set("max_line", static_cast<std::uint64_t>(ServerLimits{}.max_line));
    r.set("capabilities", std::move(caps));
    return r;
}

json::Value Protocol::status()
{
    backend::StereoBridge& b = ctl_.bridge();
    const LiveController::Diagnostics d = ctl_.diagnostics();
    json::Value r = json::Value::object();
    const char* state = "processing";
    if (ctl_.shutting_down() || b.is_stopped())
        state = "stopping";
    else if (d.engine_failed || (b.prepared_rate() == 0 && b.failed_rate() != 0))
        state = "engine_failed";
    else if (b.prepared_rate() == 0)
        state = "not_ready";
    else if (d.reconfigure_in_progress)
        state = "reconfiguring";
    else if (d.suspended)
        state = "suspended";
    // M19: with the output latch engaged (smart mode), "processing" only
    // once R1-R4 hold and audio passes; until then the output is silent.
    const backend::LatchState latch = b.latch_state();
    if (latch.engaged && std::strcmp(state, "processing") == 0 && !latch.open)
        state = "not_ready";
    r.set("state", state);
    r.set("mode", ctl_.mode());
    r.set("instance_id", instance_id_);
    ctl_.check_active_preset();
    identity_fields(r);
    if (const StartupReport& st = ctl_.startup_report(); st.present) {
        json::Value o = json::Value::object();
        o.set("requested", st.requested);
        o.set("loaded", st.loaded);
        if (st.error.empty())
            o.set("error", json::Value());
        else
            o.set("error", st.error);
        r.set("startup", std::move(o));
    }
    r.set("sample_rate", b.prepared_rate());
    r.set("observed_rate", b.observed_rate());
    const std::uint32_t lat = b.prepared_rate() != 0 ? b.latency_samples() : 0;
    r.set("latency_samples", lat);
    r.set("latency_ms", b.prepared_rate() != 0 ? 1000.0 * lat / b.prepared_rate() : 0.0);
    r.set("max_cycle_frames", b.max_observed_frames());
    r.set("applied_seq", b.applied_seq());
    r.set("queued_commands", std::uint64_t{b.queued()});

    const backend::BridgeCounters& c = b.counters();
    json::Value counters = json::Value::object();
    auto put = [&counters](const char* k, const std::atomic<std::uint64_t>& v) {
        counters.set(k, v.load(std::memory_order_relaxed));
    };
    put("callbacks", c.callbacks);
    put("processed", c.processed);
    put("invalid_duration", c.invalid_duration);
    put("not_ready", c.not_ready);
    put("rate_mismatch", c.rate_mismatch);
    put("missing_input", c.missing_input);
    put("short_input", c.short_input);
    put("missing_output", c.missing_output);
    put("small_output", c.small_output);
    put("chunked", c.chunked);
    put("latch_muted", c.latch_muted);
    put("nonfinite", c.nonfinite);
    put("hold_cycles", c.hold_cycles);   // M20: R4 hold
    put("hold_releases", c.hold_releases);
    put("hold_drained_frames", c.hold_drained_frames);
    put("hold_discarded_frames", c.hold_discarded_frames);
    put("hold_overflow", c.hold_overflow);
    r.set("counters", std::move(counters));

    // M19 (additive): readiness R1-R4 and the output latch.
    json::Value rd = json::Value::object();
    rd.set("latch_engaged", latch.engaged);
    rd.set("r1_capture_linked", latch.route_capture);
    rd.set("r2_output_linked", latch.route_output);
    rd.set("r3_prepared", b.prepared_for_graph());
    rd.set("r4_latch_open", latch.open);
    rd.set("generation", std::uint64_t{latch.generation});
    rd.set("hold_frames", std::uint64_t{latch.hold_frames});   // M20: startup latency added now
    r.set("readiness", std::move(rd));

    // v1.1 (additive): effect switches. "enabled" is the desired state,
    // "state" what the audio thread reports (on, off, turning_on,
    // turning_off); unprepared, the configured state.
    json::Value stages = json::Value::object();
    for (std::size_t i = 0; i < dsp::effect_stage_count; ++i) {
        const auto stage = static_cast<dsp::EffectStage>(i);
        const bool enabled = ctl_.desired().enabled[i];
        json::Value o = json::Value::object();
        o.set("enabled", enabled);
        o.set("state", b.prepared_rate() != 0 ? dsp::to_string(b.chain().stage_state(stage))
                                              : (enabled ? "on" : "off"));
        stages.set(stage_key(stage), std::move(o));
    }
    r.set("stages", std::move(stages));

    json::Value rc = json::Value::object();
    rc.set("in_progress", d.reconfigure_in_progress);
    rc.set("count", d.reconfigures);
    rc.set("failures", d.reconfigure_failures);
    if (d.last_reconfigure_ms >= 0.0)
        rc.set("last_ms", d.last_reconfigure_ms);
    rc.set("compactions", d.compactions);
    rc.set("busy_rejections", d.busy_rejections);
    r.set("reconfigure", std::move(rc));

    json::Value eq = json::Value::object();
    eq.set("live", ctl_.eq_live());
    eq.set("state", d.eq_state);
    eq.set("designs", d.designs);
    eq.set("design_failures", d.design_failures);
    eq.set("stale_designs", d.stale_designs);
    eq.set("publications", d.eq_publishes);
    if (d.last_design_ms >= 0.0)
        eq.set("last_design_ms", d.last_design_ms);
    r.set("equalizer", std::move(eq));

    json::Value tk = json::Value::object();
    tk.set("open", std::uint64_t{ctl_.open_tickets()});
    tk.set("issued", ctl_.tickets_issued());
    r.set("tickets", std::move(tk));

    const float g = b.chain().limiter().metered_gain();
    r.set("limiter_gain_reduction_db", g > 0.0F && g < 1.0F ? -20.0 * std::log10(static_cast<double>(g)) : 0.0);
    if (!options_.socket_path.empty())
        r.set("control_socket", options_.socket_path);
    return r;
}

void Protocol::identity_fields(json::Value& r) const
{
    const PresetIdentity& p = ctl_.identity();
    r.set("preset", p.name);
    r.set("preset_modified", ctl_.preset_modified());
    r.set("preset_source", to_string(p.source));
    if (p.source == PresetIdentity::Source::custom) {
        r.set("preset_id", p.id);
        r.set("preset_revision", p.revision);
    } else {
        r.set("preset_id", json::Value());
        r.set("preset_revision", json::Value());
    }
    if (p.source == PresetIdentity::Source::unsaved && !p.detached_id.empty()) {
        json::Value d = json::Value::object();
        d.set("id", p.detached_id);
        d.set("name", p.detached_name);
        d.set("reason", p.detached_reason);
        r.set("detached_from", std::move(d));
    }
}

json::Value Protocol::parameters()
{
    ctl_.check_active_preset();
    json::Value list = json::Value::array();
    const ChainConfig& cfg = ctl_.desired();
    for (const ParamInfo& p : parameter_table()) {
        json::Value o = json::Value::object();
        o.set("id", p.name);
        o.set("type", to_string(p.type));
        if (p.unit[0] != '\0')
            o.set("unit", p.unit);
        if (p.type == ParamType::bands) {
            o.set("max_bands", static_cast<std::uint64_t>(dsp::FirEqualizerConfig::max_bands));
            json::Value band = json::Value::object();
            json::Value f = json::Value::object();
            f.set("min_exclusive", 0.0);
            f.set("max_exclusive", "nyquist");
            band.set("frequency_hz", std::move(f));
            json::Value g = json::Value::object();
            g.set("min", dsp::FirEqualizerConfig::min_gain_db);
            g.set("max", dsp::FirEqualizerConfig::max_gain_db);
            band.set("gain_db", std::move(g));
            json::Value w = json::Value::object();
            w.set("min", dsp::FirEqualizerConfig::min_bandwidth_octaves);
            w.set("max", dsp::FirEqualizerConfig::max_bandwidth_octaves);
            band.set("bandwidth_octaves", std::move(w));
            o.set("band", std::move(band));
            // Cross-band limit on the summed bell responses: enforced by the
            // engine only (clients cannot evaluate the design's bell shape).
            o.set("max_combined_gain_db", dsp::FirEqualizerConfig::max_combined_gain_db);
        } else if (p.type != ParamType::boolean) {
            o.set("min", p.min);
            o.set("max", p.max);
            if (p.has_off_value)
                o.set("off_value", p.off_value);
            if (p.step > 0.0)
                o.set("step", p.step);
            if (p.parity != ParamParity::none)
                o.set("parity", to_string(p.parity));
            if (p.max_rate_fraction > 0.0)
                o.set("max_exclusive_rate_fraction", p.max_rate_fraction);
        }
        o.set("default", value_json(p.id, default_value(p.id)));
        o.set("class", to_string(ctl_.effective_class(p.id)));
        if (p.ramp_ms > 0.0 && ctl_.effective_class(p.id) != ParamClass::reconfigure)
            o.set("ramp_ms", p.ramp_ms);
        if (p.group[0] != '\0')
            o.set("group", p.group);
        o.set("description", p.description);
        o.set("value", value_json(p.id, get_value(cfg, p.id)));
        o.set("state", ctl_.param_pending(p.id) ? "pending" : "applied");
        list.push(std::move(o));
    }
    json::Value r = json::Value::object();
    identity_fields(r);
    r.set("parameters", std::move(list));
    return r;
}

std::optional<std::string> Protocol::handle_request(ClientId client, const std::string& line)
{
    json::Value req;
    json::ParseError perr;
    const json::Value null_id;
    if (!json::parse(line, req, perr))
        return error_response(null_id, "bad_request",
                              "invalid JSON at byte " + std::to_string(perr.offset) + ": " + perr.message);
    if (!req.is_object())
        return error_response(null_id, "bad_request", "a request must be a JSON object");

    json::Value id;
    if (const json::Value* i = req.find("id")) {
        if (i->is_array() || i->is_object())
            return error_response(null_id, "bad_request", "id must be a string, number or null");
        id = *i;
    }
    const json::Value* v = req.find("v");
    if (v == nullptr || !v->is_number())
        return error_response(id, "bad_request", "missing protocol version \"v\"");
    if (v->as_number() != protocol_version)
        return error_response(id, "unsupported_version", "this engine speaks protocol v1");
    const json::Value* cmdv = req.find("cmd");
    if (cmdv == nullptr || !cmdv->is_string())
        return error_response(id, "bad_request", "missing \"cmd\"");
    const std::string& cmd = cmdv->as_string();

    auto fail = [&id](const Failure& f) { return error_response(id, f.code, f.message, f.params); };

    if (cmd == "hello" || cmd == "get_status" || cmd == "get_parameters") {
        if (auto f = allowed(req, {}))
            return fail(*f);
        if (cmd == "hello")
            return ok_response(id, hello());
        if (cmd == "get_status")
            return ok_response(id, status());
        return ok_response(id, parameters());
    }

    if (cmd == "get_ticket") {
        if (auto f = allowed(req, {"ticket"}))
            return fail(*f);
        const json::Value* t = req.find("ticket");
        if (t == nullptr || !t->is_number() || t->as_number() < 1 || t->as_number() != std::floor(t->as_number())
            || t->as_number() > 9.0e15)
            return error_response(id, "bad_request", "ticket must be a positive integer");
        return ok_response(id, ticket_object(static_cast<std::uint64_t>(t->as_number())));
    }

    RequestOutcome outcome;
    if (cmd == "set_parameters") {
        if (auto f = allowed(req, {"changes", "allow_reconfigure"}))
            return fail(*f);
        bool allow = false;
        if (auto f = optional_bool(req, "allow_reconfigure", allow))
            return fail(*f);
        const json::Value* changes = req.find("changes");
        if (changes == nullptr || !changes->is_array() || changes->items().empty())
            return error_response(id, "bad_request", "changes must be a non-empty array");
        if (changes->items().size() > backend::max_batch)
            return error_response(id, "bad_request",
                                  "at most " + std::to_string(backend::max_batch) + " changes per request");
        std::vector<Change> list;
        for (const json::Value& c : changes->items()) {
            const json::Value* name = c.is_object() ? c.find("param") : nullptr;
            const json::Value* value = c.is_object() ? c.find("value") : nullptr;
            if (name == nullptr || value == nullptr || !name->is_string() || c.members().size() != 2)
                return error_response(id, "bad_request", "each change is {\"param\": <id>, \"value\": <value>}");
            const std::optional<ParamId> p = find_parameter(name->as_string());
            if (!p)
                return error_response(id, "unknown_parameter", "unknown parameter: " + name->as_string(),
                                      {name->as_string()});
            ParamValue pv;
            if (auto f = parse_value(*p, *value, pv))
                return fail(*f);
            list.emplace_back(*p, std::move(pv));
        }
        outcome = ctl_.set_parameters(list, allow);
    } else if (cmd == "load_preset") {
        if (auto f = allowed(req, {"preset", "allow_reconfigure"}))
            return fail(*f);
        bool allow = false;
        if (auto f = optional_bool(req, "allow_reconfigure", allow))
            return fail(*f);
        const json::Value* p = req.find("preset");
        backend::Preset preset{};
        if (p == nullptr || !p->is_string())
            return error_response(id, "bad_request", "preset must be a string");
        if (!backend::parse_preset(p->as_string().c_str(), preset))
            return error_response(id, "invalid_value", "unknown preset: " + p->as_string() + " (neutral, demo)");
        outcome = ctl_.load_preset(preset, allow);
    } else if (cmd == "load_config") {
        if (auto f = allowed(req, {"parameters", "label", "allow_reconfigure"}))
            return fail(*f);
        bool allow = false;
        if (auto f = optional_bool(req, "allow_reconfigure", allow))
            return fail(*f);
        const json::Value* params = req.find("parameters");
        if (params == nullptr)
            return error_response(id, "bad_request", "parameters (a complete configuration) is required");
        ChainConfig cfg = ctl_.desired();
        if (auto f = parse_parameter_set(*params, true, cfg))
            return fail(*f);
        PresetIdentity label;
        if (auto f = parse_label(req.find("label"), false, label))
            return fail(*f);
        outcome = ctl_.load_config(cfg, std::move(label), allow);
    } else if (cmd == "adopt_preset" || cmd == "detach_preset") {
        // Identity only: synchronous, no ticket, no audio change.
        RequestOutcome o;
        if (cmd == "adopt_preset") {
            if (auto f = allowed(req, {"label", "parameters"}))
                return fail(*f);
            PresetIdentity label;
            if (auto f = parse_label(req.find("label"), true, label))
                return fail(*f);
            const json::Value* params = req.find("parameters");
            ChainConfig cfg = ctl_.desired();
            if (params != nullptr) {
                if (auto f = parse_parameter_set(*params, true, cfg))
                    return fail(*f);
            }
            o = ctl_.adopt_preset(std::move(label), params != nullptr ? &cfg : nullptr);
        } else {
            // "preset_id": "id" is the request id of every command.
            if (auto f = allowed(req, {"preset_id"}))
                return fail(*f);
            const json::Value* pid = req.find("preset_id");
            if (pid == nullptr || !pid->is_string() || !valid_preset_id(pid->as_string()))
                return error_response(id, "bad_request", "preset_id must be 32 lowercase hexadecimal characters");
            o = ctl_.detach_preset(pid->as_string(), "deleted");
        }
        if (!o.ok)
            return error_response(id, o.code, o.message, o.params);
        json::Value res = json::Value::object();
        identity_fields(res);
        return ok_response(id, std::move(res));
    } else {
        if (options_.extra) {
            if (std::optional<ProtocolOptions::Extra> e = options_.extra(cmd, req)) {
                if (!e->ok)
                    return error_response(id, e->code, e->message);
                return ok_response(id, std::move(e->result));
            }
        }
        return error_response(id, "unknown_command", "unknown command: " + cmd);
    }

    if (!outcome.ok)
        return error_response(id, outcome.code, outcome.message, outcome.params);
    const Ticket* t = ctl_.ticket(outcome.ticket);
    if (t != nullptr && t->terminal())
        return ok_response(id, ticket_object(outcome.ticket));
    waiters_.push_back(Waiter{client, id, outcome.ticket, Clock::now() + options_.response_wait});
    return std::nullopt;
}

void Protocol::client_closed(ClientId client)
{
    std::erase_if(waiters_, [client](const Waiter& w) { return w.client == client; });
}

void Protocol::tick(Clock::time_point now)
{
    // Answer in creation order (each client has at most one waiter).
    std::vector<Waiter> done;
    std::erase_if(waiters_, [&](const Waiter& w) {
        const Ticket* t = ctl_.ticket(w.ticket);
        if (t == nullptr || t->terminal() || now >= w.deadline) {
            done.push_back(w);
            return true;
        }
        return false;
    });
    for (const Waiter& w : done)
        if (completer_)
            completer_(w.client, ok_response(w.id, ticket_object(w.ticket)));
}

void Protocol::flush_waiters()
{
    tick(Clock::time_point::max());
}

} // namespace ciayn::control
