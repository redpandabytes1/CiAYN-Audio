#include <ciayn/control/protocol.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <random>

#ifndef CIAYN_ENGINE_VERSION
#define CIAYN_ENGINE_VERSION "unknown"
#endif

namespace ciayn::control {

namespace {

struct Failure {
    std::string code;
    std::string message;
    std::vector<std::string> params;
};

json::Value names(const std::vector<std::string>& v)
{
    json::Value a = json::Value::array();
    for (const auto& s : v)
        a.push(s);
    return a;
}

json::Value value_json(ParamId id, const ParamValue& v)
{
    if (info(id).type != ParamType::bands)
        return v.number;
    json::Value a = json::Value::array();
    for (const auto& b : v.bands) {
        json::Value o = json::Value::object();
        o.set("frequency_hz", b.frequency_hz);
        o.set("gain_db", b.gain_db);
        o.set("bandwidth_octaves", b.bandwidth_octaves);
        a.push(std::move(o));
    }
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

// Parses one change value according to the parameter's type.
std::optional<Failure> parse_value(ParamId id, const json::Value& v, ParamValue& out)
{
    const ParamInfo& p = info(id);
    const std::vector<std::string> who{p.name};
    if (p.type == ParamType::bands) {
        if (!v.is_array())
            return Failure{"invalid_value", std::string(p.name) + " must be an array of bands", who};
        if (v.items().size() > dsp::FirEqualizerConfig::max_bands)
            return Failure{"out_of_range", "at most " + std::to_string(dsp::FirEqualizerConfig::max_bands)
                               + " bands", who};
        for (const json::Value& b : v.items()) {
            if (!b.is_object())
                return Failure{"invalid_value", "each band must be an object", who};
            const json::Value* f = b.find("frequency_hz");
            const json::Value* g = b.find("gain_db");
            const json::Value* w = b.find("bandwidth_octaves");
            if (b.members().size() != 3 || f == nullptr || g == nullptr || w == nullptr
                || !f->is_number() || !g->is_number() || !w->is_number())
                return Failure{"invalid_value",
                               "a band is {frequency_hz, gain_db, bandwidth_octaves} (numbers)", who};
            out.bands.push_back({f->as_number(), g->as_number(), w->as_number()});
        }
        return std::nullopt;
    }
    if (!v.is_number())
        return Failure{"invalid_value", std::string(p.name) + " must be a number", who};
    out.number = v.as_number();
    if (p.type == ParamType::integer && out.number != std::floor(out.number))
        return Failure{"invalid_value", std::string(p.name) + " must be an integer", who};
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
    for (const char* c : {"hello", "get_status", "get_parameters", "set_parameters", "load_preset", "get_ticket"})
        cmds.push(c);
    for (const auto& c : options_.extra_commands)
        cmds.push(c);
    caps.set("commands", std::move(cmds));
    json::Value presets = json::Value::array();
    presets.push("neutral");
    presets.push("demo");
    caps.set("presets", std::move(presets));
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
    r.set("state", state);
    r.set("mode", ctl_.mode());
    r.set("instance_id", instance_id_);
    r.set("preset", ctl_.preset_name());
    r.set("preset_modified", ctl_.preset_modified());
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
    r.set("counters", std::move(counters));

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

json::Value Protocol::parameters()
{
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
        } else {
            o.set("min", p.min);
            o.set("max", p.max);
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
    r.set("preset", ctl_.preset_name());
    r.set("preset_modified", ctl_.preset_modified());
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
