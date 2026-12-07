// SPDX-License-Identifier: GPL-3.0-or-later
// Protocol v1 handler (M15 §2.1) without sockets: request validation, id
// echo, every command, deferred answers (terminal before 250 ms, or pending
// at 250 ms), get_ticket states, waiter cleanup on disconnect/shutdown, and
// 200 000 mutated requests: every one gets exactly one well-formed v1
// response that round-trips through the JSON parser (run under ASan/UBSan
// in the sanitizer build).

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/protocol.hpp>

#include "test_check.hpp"

#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace ciayn::control;
using ciayn::backend::PortBuffer;
using ciayn::backend::Preset;
using ciayn::backend::StereoBridge;
using ciayn::test::check;
using namespace std::chrono_literals;

struct Rig {
    StereoBridge bridge;
    LiveController ctl;
    Protocol proto;
    std::map<ClientId, std::vector<std::string>> done;
    std::vector<float> buf = std::vector<float>(256, 0.1F);
    std::vector<float> out = std::vector<float>(256);

    Rig() : ctl(bridge, (static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), Preset::neutral)), Preset::neutral)),
            proto(ctl)
    {
        proto.set_completer([this](ClientId c, const std::string& l) { done[c].push_back(l); });
        block();
        ctl.tick();
        block();
        ctl.tick();
    }

    void block()
    {
        static_cast<void>(bridge.process(PortBuffer{buf.data(), 256}, PortBuffer{buf.data(), 256},
                                         PortBuffer{out.data(), 256}, PortBuffer{out.data(), 256}, 256, 1, 48000));
    }

    json::Value call(const std::string& line, ClientId c = 1)
    {
        const std::optional<std::string> r = proto.handle_request(c, line);
        json::Value v;
        json::ParseError e;
        if (!r || !json::parse(*r, v, e))
            return json::Value();
        return v;
    }
};

std::string code(const json::Value& r)
{
    const json::Value* e = r.find("error");
    const json::Value* c = e != nullptr ? e->find("code") : nullptr;
    return c != nullptr && c->is_string() ? c->as_string() : "";
}

bool is_ok(const json::Value& r)
{
    const json::Value* ok = r.find("ok");
    return ok != nullptr && ok->is_bool() && ok->as_bool();
}

std::string state_of(const json::Value& r)
{
    const json::Value* res = r.find("result");
    const json::Value* s = res != nullptr ? res->find("state") : nullptr;
    return s != nullptr && s->is_string() ? s->as_string() : "";
}

// M19: readiness R1-R4 in get_status; "processing" only with the latch open.
void readiness_status()
{
    Rig r;
    auto status = [&r] { return r.call(R"({"v":1,"cmd":"get_status"})"); };
    auto flag = [](const json::Value& s, const char* k) {
        const json::Value* v = s.find("result")->find("readiness")->find(k);
        return v != nullptr && v->is_bool() && v->as_bool();
    };
    json::Value s = status();
    check(state_of(s) == "processing" && !flag(s, "latch_engaged"),
          "readiness: latch not engaged (manual mode) -> processing as before");

    r.bridge.engage_output_latch();
    r.block();
    r.ctl.tick();
    s = status();
    check(state_of(s) == "not_ready" && flag(s, "latch_engaged") && flag(s, "r3_prepared") && !flag(s, "r1_capture_linked")
              && !flag(s, "r4_latch_open"),
          "readiness: engaged, no routes -> not_ready, R3 only");
    r.bridge.set_route(true, true);
    r.block();
    r.ctl.tick();
    s = status();
    check(state_of(s) == "not_ready" && flag(s, "r1_capture_linked") && flag(s, "r2_output_linked")
              && !flag(s, "r4_latch_open"),
          "readiness: R1-R3, R4 confirming -> still not_ready");
    for (int i = 0; i < 3; ++i)
        r.block();
    r.ctl.tick();
    s = status();
    check(state_of(s) == "processing" && flag(s, "r4_latch_open")
              && s.find("result")->find("counters")->find("latch_muted")->as_number() >= 2,
          "readiness: R4 -> processing; muted cycles counted");
    r.bridge.set_route(true, false);
    r.block();
    r.ctl.tick();
    check(state_of(status()) == "not_ready", "readiness: output route lost -> not_ready");
}

void commands()
{
    Rig r;
    json::Value h = r.call(R"({"v":1,"id":"abc","cmd":"hello"})");
    check(is_ok(h) && h.find("id")->as_string() == "abc" && h.find("v")->as_number() == 1,
          "hello: ok, string id echoed");
    check(r.call(R"({"v":1,"id":null,"cmd":"hello"})").find("id")->is_null()
              && r.call(R"({"v":1,"cmd":"hello"})").find("id")->is_null()
              && r.call(R"({"v":1,"id":4.5,"cmd":"hello"})").find("id")->as_number() == 4.5,
          "null / missing / numeric ids echoed");
    check(code(r.call(R"({"v":1,"id":{},"cmd":"hello"})")) == "bad_request", "object id: bad_request");
    check(code(r.call(R"({"id":1,"cmd":"hello"})")) == "bad_request", "missing v: bad_request");
    check(code(r.call(R"({"v":"1","cmd":"hello"})")) == "bad_request", "string v: bad_request");
    check(code(r.call(R"({"v":2,"cmd":"hello"})")) == "unsupported_version", "v 2: unsupported_version");
    check(code(r.call(R"({"v":1})")) == "bad_request", "missing cmd: bad_request");
    check(code(r.call(R"({"v":1,"cmd":"hello","x":1})")) == "bad_request", "unknown member: bad_request");
    check(code(r.call(R"({"v":1,"cmd":"HELLO"})")) == "unknown_command", "commands are case-sensitive");
    check(code(r.call("not json")) == "bad_request" && code(r.call("")) == "bad_request"
              && code(r.call("[]")) == "bad_request",
          "malformed / empty / non-object: bad_request");
    check(code(r.call(R"({"v":1,"cmd":"hello","v":1})")) == "bad_request", "duplicate key: bad_request");

    json::Value s = r.call(R"({"v":1,"cmd":"get_status"})");
    const json::Value* res = s.find("result");
    check(is_ok(s) && res->find("state")->as_string() == "processing" && res->find("latency_samples")->as_number() == 751
              && res->find("counters")->find("processed") != nullptr,
          "get_status: state, latency, counters");
    json::Value p = r.call(R"({"v":1,"cmd":"get_parameters"})");
    check(is_ok(p) && p.find("result")->find("parameters")->items().size() == 32, "get_parameters: 32 entries");

    // set_parameters forms.
    auto set = [&](const std::string& changes, const char* extra = "") {
        return r.call(std::string(R"({"v":1,"id":9,"cmd":"set_parameters","changes":)") + changes + extra + "}");
    };
    check(code(set("{}")) == "bad_request" && code(set("[]")) == "bad_request", "changes must be a non-empty array");
    check(code(set(R"([{"param":"limiter.ceiling_db"}])")) == "bad_request", "change without value: bad_request");
    check(code(set(R"([{"param":"limiter.ceiling_db","value":-2,"x":1}])")) == "bad_request",
          "change with an extra member: bad_request");
    check(code(set(R"([{"param":"limiter.nope","value":-2}])")) == "unknown_parameter", "unknown_parameter");
    check(code(set(R"([{"param":"limiter.ceiling_db","value":true}])")) == "invalid_value", "bool value: invalid_value");
    check(code(set(R"([{"param":"equalizer.tap_count","value":511.5}])", R"(,"allow_reconfigure":true)")) == "invalid_value",
          "fractional integer: invalid_value");
    check(code(set(R"([{"param":"equalizer.bands","value":[{"frequency_hz":100,"gain_db":1}]}])")) == "invalid_value",
          "band missing a member: invalid_value");
    check(code(set(R"([{"param":"limiter.ceiling_db","value":-2}])", R"(,"allow_reconfigure":1)")) == "bad_request",
          "non-boolean allow_reconfigure: bad_request");
    std::string many = "[";
    for (int i = 0; i < 33; ++i)
        many += std::string(i ? "," : "") + R"({"param":"limiter.ceiling_db","value":-2})";
    check(code(set(many + "]")) == "bad_request", "more than 32 changes: bad_request");
    check(code(r.call(R"({"v":1,"cmd":"get_ticket","ticket":0})")) == "bad_request"
              && code(r.call(R"({"v":1,"cmd":"get_ticket","ticket":1.5})")) == "bad_request"
              && code(r.call(R"({"v":1,"cmd":"get_ticket"})")) == "bad_request",
          "get_ticket: ticket must be a positive integer");
    check(state_of(r.call(R"({"v":1,"cmd":"get_ticket","ticket":99})")) == "unknown", "get_ticket: unknown id");
    check(code(r.call(R"({"v":1,"cmd":"load_preset"})")) == "bad_request"
              && code(r.call(R"({"v":1,"cmd":"load_preset","preset":"x"})")) == "invalid_value",
          "load_preset: missing / unknown preset");
}

void deferred()
{
    Rig r;
    // No audio between: the answer is deferred, then pending at 250 ms.
    const auto line = R"({"v":1,"id":5,"cmd":"set_parameters","changes":[{"param":"limiter.ceiling_db","value":-3}]})";
    check(!r.proto.handle_request(7, line).has_value() && r.proto.waiting(), "set: answer deferred while pending");
    r.ctl.tick();
    r.proto.tick(Clock::now() + 100ms);
    check(r.done[7].empty(), "not answered before 250 ms while pending");
    r.proto.tick(Clock::now() + 260ms);
    json::Value v;
    json::ParseError e;
    check(r.done[7].size() == 1 && json::parse(r.done[7][0], v, e) && state_of(v) == "pending"
              && v.find("id")->as_number() == 5 && v.find("result")->find("ticket")->as_number() == 1,
          "after 250 ms: answered pending with the ticket id");
    r.block();
    r.ctl.tick();
    check(state_of(r.call(R"({"v":1,"cmd":"get_ticket","ticket":1})")) == "applied", "get_ticket: applied later");

    // Terminal before the deadline: answered at once by tick().
    check(!r.proto.handle_request(8, R"({"v":1,"id":6,"cmd":"set_parameters","changes":[{"param":"surround.width","value":1.2}]})")
              .has_value(),
          "second set deferred");
    r.block();
    r.ctl.tick();
    r.proto.tick(Clock::now());
    check(r.done[8].size() == 1 && json::parse(r.done[8][0], v, e) && state_of(v) == "applied",
          "answered as soon as the ticket is applied (before 250 ms)");
    const json::Value* vals = v.find("result")->find("values");
    check(vals != nullptr && vals->find("surround.width")->as_number() == 1.2
              && v.find("result")->find("latency_samples")->as_number() == 751,
          "applied answer carries values and latency");

    // Disconnect drops the waiter (the ticket still runs).
    static_cast<void>(r.proto.handle_request(9, R"({"v":1,"id":1,"cmd":"set_parameters","changes":[{"param":"surround.width","value":1.4}]})"));
    r.proto.client_closed(9);
    check(!r.proto.waiting(), "client_closed: its waiter is dropped");
    r.block();
    r.ctl.tick();
    check(state_of(r.call(R"({"v":1,"cmd":"get_ticket","ticket":3})")) == "applied",
          "ticket of a disconnected client still reaches its terminal state");

    // Shutdown: waiters answered with cancelled.
    static_cast<void>(r.proto.handle_request(10, R"({"v":1,"id":1,"cmd":"set_parameters","changes":[{"param":"surround.width","value":1.5}]})"));
    r.ctl.shutdown();
    r.proto.flush_waiters();
    check(r.done[10].size() == 1 && json::parse(r.done[10][0], v, e) && state_of(v) == "cancelled"
              && v.find("result")->find("reason")->as_string() == "shutting_down"
              && !r.proto.waiting(),
          "shutdown: waiting request answered 'cancelled' (shutting_down)");
    check(code(r.call(R"({"v":1,"cmd":"set_parameters","changes":[{"param":"surround.width","value":1.1}]})")) == "shutting_down",
          "after shutdown: shutting_down");
    check(is_ok(r.call(R"({"v":1,"cmd":"get_status"})")), "read-only commands still answer during shutdown");
}

// ---------------------------------------------------------------------------
// M16: engine identity and structured validation metadata.

const json::Value& result_of(const json::Value& r)
{
    static const json::Value none;
    const json::Value* res = r.find("result");
    return res != nullptr ? *res : none;
}

double num_or(const json::Value& o, const char* key, double dflt)
{
    const json::Value* v = o.find(key);
    return v != nullptr && v->is_number() ? v->as_number() : dflt;
}

void identity()
{
    Rig a;
    Rig b;
    const json::Value h = a.call(R"({"v":1,"id":1,"cmd":"hello"})");
    const json::Value s = a.call(R"({"v":1,"id":2,"cmd":"get_status"})");
    const json::Value* hid = result_of(h).find("instance_id");
    const json::Value* sid = result_of(s).find("instance_id");
    bool hex = hid != nullptr && hid->is_string() && hid->as_string().size() == 32;
    for (const char ch : hex ? hid->as_string() : std::string())
        hex = hex && ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'));
    check(hex, "hello: instance_id is 32 lowercase hex characters");
    check(sid != nullptr && sid->is_string() && sid->as_string() == hid->as_string(),
          "get_status reports the same instance_id as hello");
    check(a.proto.instance_id() != b.proto.instance_id(), "two Protocol instances have different instance_ids");

    // preset_modified follows the preset state.
    const json::Value* pm = result_of(s).find("preset_modified");
    check(pm != nullptr && pm->is_bool() && !pm->as_bool(), "fresh engine: preset_modified false");
    static_cast<void>(a.call(R"({"v":1,"id":3,"cmd":"set_parameters","changes":[{"param":"limiter.ceiling_db","value":-3}]})"));
    a.block();
    a.ctl.tick();
    const json::Value s2 = a.call(R"({"v":1,"id":4,"cmd":"get_status"})");
    const json::Value p2 = a.call(R"({"v":1,"id":5,"cmd":"get_parameters"})");
    check(result_of(s2).find("preset_modified")->as_bool() && result_of(p2).find("preset_modified")->as_bool(),
          "after a live change: preset_modified true in get_status and get_parameters");
}

// Reference validator built ONLY from the get_parameters metadata.
struct Meta {
    std::string type;
    double min{0}, max{0}, step{0}, rate_fraction{0};
    std::string parity;
    // bands
    double max_bands{0}, gain_min{0}, gain_max{0}, bw_min{0}, bw_max{0};
    bool freq_below_nyquist{false};
    bool has_off{false};   // v1.1 off_value
    double off_value{0};
    bool known{true};   // false: metadata this validator does not understand
};

Meta meta_of(const json::Value& o)
{
    Meta m;
    m.type = o.find("type")->as_string();
    for (const auto& [k, v] : o.members()) {
        static const char* known_keys[] = {"id", "type", "unit", "min", "max", "step", "parity",
                                           "max_exclusive_rate_fraction", "max_bands", "band",
                                           "max_combined_gain_db", "default", "class", "ramp_ms",
                                           "group", "description", "value", "state", "off_value"};
        bool ok = false;
        for (const char* kk : known_keys)
            ok = ok || k == kk;
        m.known = m.known && ok;
    }
    m.min = num_or(o, "min", 0);
    m.max = num_or(o, "max", 0);
    m.step = num_or(o, "step", 0);
    m.rate_fraction = num_or(o, "max_exclusive_rate_fraction", 0);
    if (const json::Value* p = o.find("parity"))
        m.parity = p->as_string();
    if (const json::Value* off = o.find("off_value"); off != nullptr && off->is_number()) {
        m.has_off = true;
        m.off_value = off->as_number();
    }
    if (m.type == "bands") {
        m.max_bands = num_or(o, "max_bands", 0);
        const json::Value& band = *o.find("band");
        m.gain_min = num_or(*band.find("gain_db"), "min", 0);
        m.gain_max = num_or(*band.find("gain_db"), "max", 0);
        m.bw_min = num_or(*band.find("bandwidth_octaves"), "min", 0);
        m.bw_max = num_or(*band.find("bandwidth_octaves"), "max", 0);
        const json::Value* fx = band.find("frequency_hz")->find("max_exclusive");
        m.freq_below_nyquist = fx != nullptr && fx->is_string() && fx->as_string() == "nyquist";
    }
    return m;
}

bool reference_ok(const Meta& m, const ParamValue& v, double rate)
{
    if (m.type == "bands") {
        if (static_cast<double>(v.bands.size()) > m.max_bands)
            return false;
        for (const auto& b : v.bands) {
            if (!std::isfinite(b.frequency_hz) || b.frequency_hz <= 0.0)
                return false;
            if (m.freq_below_nyquist && b.frequency_hz >= 0.5 * rate)
                return false;
            if (!std::isfinite(b.gain_db) || b.gain_db < m.gain_min || b.gain_db > m.gain_max)
                return false;
            if (!std::isfinite(b.bandwidth_octaves) || b.bandwidth_octaves < m.bw_min || b.bandwidth_octaves > m.bw_max)
                return false;
        }
        return true;
    }
    const double x = v.number;
    if (m.type == "boolean")
        return x == 0.0 || x == 1.0;
    if (m.has_off && x == m.off_value)
        return true;   // "off": outside the range by design, no rate limit
    if (!std::isfinite(x) || x < m.min || x > m.max)
        return false;
    if (m.type == "integer" && x != std::floor(x))
        return false;
    if (m.step > 0) {
        const double k = (x - m.min) / m.step;
        if (std::fabs(k - std::round(k)) > 1e-9)
            return false;
    }
    if (m.parity == "odd" && std::fmod(std::fabs(x), 2.0) != 1.0)
        return false;
    if (m.parity == "even" && std::fmod(std::fabs(x), 2.0) == 1.0)
        return false;
    if (m.rate_fraction > 0 && !(x < m.rate_fraction * rate))
        return false;
    return true;
}

void metadata_matches_validation()
{
    Rig r;
    const json::Value params = r.call(R"({"v":1,"id":1,"cmd":"get_parameters"})");
    const json::Value* list = result_of(params).find("parameters");
    check(list != nullptr && list->items().size() == param_count, "get_parameters lists every parameter");
    const ChainConfig base = ChainConfig::from(r.bridge.chain());
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    bool emitted_exactly = true;
    bool all_known = true;
    int probes = 0, mismatches = 0;
    for (const json::Value& o : list->items()) {
        const ParamId id = *find_parameter(o.find("id")->as_string());
        const ParamInfo& p = info(id);
        emitted_exactly = emitted_exactly && (o.find("step") != nullptr) == (p.step > 0.0)
                          && (o.find("parity") != nullptr) == (p.parity != ParamParity::none)
                          && (o.find("max_exclusive_rate_fraction") != nullptr) == (p.max_rate_fraction > 0.0)
                          && (p.type != ParamType::integer || p.step == 1.0);
        const Meta m = meta_of(o);
        all_known = all_known && m.known;

        std::vector<ParamValue> values;
        if (m.type == "bands") {
            auto one = [&](double f, double g, double w) {
                ParamValue v;
                v.bands = {{f, g, w}};
                values.push_back(v);
            };
            values.push_back(ParamValue{});
            for (const double g : {m.gain_min, m.gain_max, m.gain_min - 0.01, m.gain_max + 0.01, 0.0, nan, inf})
                one(1000.0, g, 1.0);
            for (const double w : {m.bw_min, m.bw_max, m.bw_min - 0.001, m.bw_max + 0.01, nan})
                one(1000.0, 0.0, w);
            for (const double f : {1e-3, 0.0, -1.0, 22049.0, 22050.0, 23999.0, 24000.0, 47999.0, 48000.0, nan, inf})
                one(f, 0.0, 1.0);
            for (const double count : {m.max_bands, m.max_bands + 1}) {
                ParamValue v;
                for (int i = 0; i < static_cast<int>(count); ++i)
                    v.bands.push_back({50.0 * (i + 1), 0.0, 1.0});
                values.push_back(v);
            }
        } else {
            const double span = m.max - m.min;
            const double d = std::max(1e-6 * span, 1e-9);
            for (const double x : {m.min, m.max, m.min - d, m.max + d, m.min + 0.5 * span, nan, inf, -inf})
                values.push_back(ParamValue{x, {}});
            if (m.type == "integer" || m.step > 0)
                for (const double x : {m.min + 0.5, m.min + 1.0, m.min + 2.0, m.max - 1.0, m.min + 0.5 * m.step})
                    values.push_back(ParamValue{x, {}});
            if (m.type == "boolean")
                for (const double x : {0.0, 1.0, 0.5, 2.0, -1.0})
                    values.push_back(ParamValue{x, {}});
            if (m.has_off)
                for (const double x : {m.off_value, m.off_value + 1e-9, m.off_value - 1e-9, m.min - 1.0})
                    values.push_back(ParamValue{x, {}});
            if (m.rate_fraction > 0)
                for (const double rate : {44100.0, 48000.0, 96000.0})
                    for (const double x : {m.rate_fraction * rate - 1.0, m.rate_fraction * rate, m.rate_fraction * rate + 1.0})
                        values.push_back(ParamValue{x, {}});
        }
        for (const std::uint32_t rate : {44100U, 48000U, 96000U}) {
            for (const ParamValue& v : values) {
                bool server = check_value(id, v).empty();
                if (server) {
                    ChainConfig c = base;
                    set_value(c, id, v);
                    server = check_config(c, rate).empty();
                }
                const bool ref = reference_ok(m, v, rate);
                ++probes;
                if (server != ref) {
                    ++mismatches;
                    std::cout << "    mismatch " << p.name << " @" << rate << ": server " << server << ", metadata "
                              << ref << " (value " << (p.type == ParamType::bands ? -1.0 : v.number) << ")\n";
                }
            }
        }
    }
    check(emitted_exactly, "step / parity / max_exclusive_rate_fraction emitted exactly for the parameters that "
                           "declare them; every integer has step 1");
    check(all_known, "every metadata member is one the reference validator understands");
    std::cout << "    " << probes << " validation probes at 44.1/48/96 kHz, " << mismatches << " mismatches\n";
    check(mismatches == 0, "metadata-only reference validator agrees with engine validation on every probe");

    // Cross-parameter constraints are published but engine-only.
    const json::Value* eq = nullptr;
    for (const json::Value& o : list->items())
        if (o.find("id")->as_string() == "equalizer.bands")
            eq = &o;
    check(eq != nullptr && num_or(*eq, "max_combined_gain_db", 0) == ciayn::dsp::FirEqualizerConfig::max_combined_gain_db,
          "equalizer.bands publishes max_combined_gain_db (cross-band limit, engine-enforced)");
    ChainConfig two = base;
    two.equalizer.bands = {{1000.0, 24.0, 1.0}, {1000.0, 24.0, 1.0}};
    check(!check_config(two, 48000).empty(), "combined band gain beyond the published limit: rejected by the engine");
    // Reverb memory limit: not reached by any single-parameter probe at the
    // tested rates (room size / pre-delay extremes).
    bool memory_ok = true;
    for (const std::uint32_t rate : {44100U, 48000U, 96000U}) {
        ChainConfig c = base;
        c.reverb.room_size = info(ParamId::reverb_room_size).max;
        memory_ok = memory_ok && check_config(c, rate).empty();
        ChainConfig d2 = base;
        d2.reverb.pre_delay_ms = info(ParamId::reverb_pre_delay).max;
        memory_ok = memory_ok && check_config(d2, rate).empty();
    }
    check(memory_ok, "reverb memory limit (cross-parameter, engine-only) not reached by single-parameter extremes");
    check(check_value(ParamId::eq_tap_count, ParamValue{1024.0, {}}) == "equalizer.tap_count must be odd",
          "even tap count: same message as M15");
}

// M17 additions: load_config, adopt_preset, detach_preset, identity fields.
std::string load_config_line(const ChainConfig& c, const std::string& label, const std::string& extra = "")
{
    return R"({"v":1,"id":"L","cmd":"load_config","parameters":)" + config_json(c).dump()
        + (label.empty() ? "" : ",\"label\":" + label) + extra + "}";
}

const json::Value& result(const json::Value& r)
{
    static const json::Value none;
    const json::Value* res = r.find("result");
    return res != nullptr ? *res : none;
}

std::string str(const json::Value& o, const char* key)
{
    const json::Value* v = o.find(key);
    return v != nullptr && v->is_string() ? v->as_string() : (v != nullptr && v->is_null() ? "null" : "?");
}

void presets_m17()
{
    Rig r;
    const json::Value h = r.call(R"({"v":1,"cmd":"hello"})");
    const json::Value* caps = result(h).find("capabilities");
    std::string cmds;
    for (const json::Value& c : caps->find("commands")->items())
        cmds += c.as_string() + " ";
    check(caps->find("load_config")->as_bool() && caps->find("adopt_preset")->as_bool()
              && caps->find("detach_preset")->as_bool() && caps->find("max_line")->as_number() == 16384
              && cmds.find("load_config") != std::string::npos && cmds.find("detach_preset") != std::string::npos,
          "hello: load_config / adopt_preset / detach_preset / max_line capabilities (additive)");

    json::Value st = result(r.call(R"({"v":1,"cmd":"get_status"})"));
    check(str(st, "preset") == "neutral" && str(st, "preset_source") == "factory" && str(st, "preset_id") == "null"
              && st.find("preset_revision")->is_null() && st.find("detached_from") == nullptr
              && st.find("startup") == nullptr,
          "status: factory identity fields; no startup report without one");

    const std::string id = "0123456789abcdef0123456789abcdef";
    const std::string label = R"({"source":"custom","id":")" + id + R"(","name":"Late night","revision":3})";
    ChainConfig c = r.ctl.desired();
    c.limiter.ceiling_db = -4.0;
    c.surround.width = 0.5;
    const std::optional<std::string> deferred = r.proto.handle_request(1, load_config_line(c, label));
    json::Value tk;
    if (deferred) {
        json::ParseError e;
        static_cast<void>(json::parse(*deferred, tk, e));
    } else {
        for (int i = 0; i < 5; ++i) {
            r.block();
            r.ctl.tick();
            r.proto.tick(Clock::now());
        }
        json::ParseError e;
        if (!r.done[1].empty())
            static_cast<void>(json::parse(r.done[1].back(), tk, e));
    }
    check(state_of(tk) == "applied" && str(result(tk), "kind") == "preset" && str(result(tk), "preset") == "Late night"
              && str(result(tk), "preset_source") == "custom" && str(result(tk), "preset_id") == id,
          "load_config: one preset ticket, applied, labelled");
    st = result(r.call(R"({"v":1,"cmd":"get_status"})"));
    check(str(st, "preset") == "Late night" && str(st, "preset_source") == "custom" && str(st, "preset_id") == id
              && st.find("preset_revision")->as_number() == 3 && !st.find("preset_modified")->as_bool(),
          "status after load_config: custom identity, revision, not modified");
    const json::Value gp = result(r.call(R"({"v":1,"cmd":"get_parameters"})"));
    check(str(gp, "preset_source") == "custom" && str(gp, "preset_id") == id,
          "get_parameters carries the identity fields");

    // Validation of the whole request.
    json::Value missing = config_json(c);
    json::Value partial = json::Value::object();
    for (const auto& [k, v] : missing.members())
        if (k != "limiter.release_ms")
            partial.set(k, v);
    const json::Value inc = r.call(R"({"v":1,"cmd":"load_config","parameters":)" + partial.dump() + "}");
    check(code(inc) == "invalid_value" && inc.find("error")->find("message")->as_string().find("limiter.release_ms")
                                              != std::string::npos,
          "load_config with a missing parameter: invalid_value naming it");
    json::Value extra = config_json(c);
    extra.set("limiter.colour", 1);
    check(code(r.call(R"({"v":1,"cmd":"load_config","parameters":)" + extra.dump() + "}")) == "unknown_parameter",
          "load_config with an unknown parameter: unknown_parameter");
    ChainConfig bad = c;
    bad.limiter.ceiling_db = -1.5;
    json::Value badj = config_json(bad);
    badj.set("limiter.ceiling_db", 7);
    check(code(r.call(R"({"v":1,"cmd":"load_config","parameters":)" + badj.dump() + "}")) == "out_of_range"
              && str(result(r.call(R"({"v":1,"cmd":"get_status"})")), "preset") == "Late night",
          "load_config with one out-of-range value: rejected, nothing changed");
    check(code(r.call(load_config_line(c, R"({"source":"factory","preset":"demo"})"))) == "bad_request"
              && code(r.call(load_config_line(c, R"({"source":"custom","id":"../x","name":"a","revision":1})")))
                  == "bad_request"
              && code(r.call(load_config_line(c, R"({"source":"custom","id":")" + id + R"(","name":"a"})")))
                  == "bad_request"
              && code(r.call(load_config_line(c, label, R"(,"x":1)"))) == "bad_request",
          "load_config: bad labels and unknown members refused");
    check(code(r.call(R"({"v":1,"cmd":"load_config"})")) == "bad_request", "load_config without parameters: bad_request");

    // adopt_preset
    const std::string label2 = R"({"source":"custom","id":")" + id + R"(","name":"Renamed","revision":4})";
    json::Value a = r.call(R"({"v":1,"cmd":"adopt_preset","label":)" + label2 + "}");
    check(is_ok(a) && str(result(a), "preset") == "Renamed" && result(a).find("preset_revision")->as_number() == 4,
          "adopt_preset (rename only): identity follows, answered at once");
    ChainConfig other = c;
    other.surround.width = 0.9;
    a = r.call(R"({"v":1,"cmd":"adopt_preset","label":)" + label2 + R"(,"parameters":)" + config_json(other).dump()
               + "}");
    check(code(a) == "conflict", "adopt_preset with different parameters: conflict");
    check(code(r.call(R"({"v":1,"cmd":"adopt_preset","label":{"source":"unsaved"}})")) == "bad_request"
              && code(r.call(R"({"v":1,"cmd":"adopt_preset"})")) == "bad_request",
          "adopt_preset needs a custom label");

    // detach_preset
    check(code(r.call(R"({"v":1,"cmd":"detach_preset","preset_id":"ffffffffffffffffffffffffffffffff"})")) == "conflict"
              && code(r.call(R"({"v":1,"cmd":"detach_preset","preset_id":"nope"})")) == "bad_request",
          "detach_preset: other id conflict, malformed id bad_request");
    const auto issued = r.ctl.tickets_issued();
    json::Value d = r.call(R"({"v":1,"cmd":"detach_preset","preset_id":")" + id + R"("})");
    const json::Value* df = result(d).find("detached_from");
    check(is_ok(d) && str(result(d), "preset") == "unsaved" && str(result(d), "preset_source") == "unsaved"
              && str(result(d), "preset_id") == "null" && result(d).find("preset_modified")->as_bool()
              && df != nullptr && str(*df, "id") == id && str(*df, "name") == "Renamed"
              && str(*df, "reason") == "deleted" && r.ctl.tickets_issued() == issued,
          "detach_preset: unsaved, detached_from, modified, no ticket");
    check(is_ok(r.call(R"({"v":1,"cmd":"detach_preset","preset_id":")" + id + R"("})")),
          "detach_preset again: idempotent ok");

    // Startup report.
    StartupReport rep;
    rep.present = true;
    rep.requested = "startup";
    rep.loaded = "neutral";
    rep.error = "preset file missing";
    r.ctl.set_startup_report(rep);
    st = result(r.call(R"({"v":1,"cmd":"get_status"})"));
    const json::Value* sr = st.find("startup");
    check(sr != nullptr && str(*sr, "requested") == "startup" && str(*sr, "loaded") == "neutral"
              && str(*sr, "error") == "preset file missing",
          "status: startup {requested, loaded, error}");

    // Unsaved label.
    ChainConfig u = c;
    u.surround.width = 0.2;
    static_cast<void>(r.proto.handle_request(2, load_config_line(u, R"({"source":"unsaved"})")));
    for (int i = 0; i < 5; ++i) {
        r.block();
        r.ctl.tick();
        r.proto.tick(Clock::now());
    }
    st = result(r.call(R"({"v":1,"cmd":"get_status"})"));
    check(str(st, "preset_source") == "unsaved" && st.find("detached_from") == nullptr
              && st.find("preset_modified")->as_bool(),
          "load_config with an unsaved label: unsaved identity, modified");
}

void fuzz()
{
    Rig r;
    std::vector<std::string> corpus = {
        R"({"v":1,"id":1,"cmd":"hello"})",
        R"({"v":1,"id":2,"cmd":"get_status"})",
        R"({"v":1,"id":3,"cmd":"get_parameters"})",
        R"({"v":1,"id":4,"cmd":"set_parameters","changes":[{"param":"limiter.ceiling_db","value":-3}]})",
        R"({"v":1,"id":5,"cmd":"set_parameters","changes":[{"param":"surround.width","value":1.2},{"param":"clarity.attack_ms","value":5}]})",
        R"({"v":1,"id":6,"cmd":"set_parameters","changes":[{"param":"equalizer.bands","value":[{"frequency_hz":1000,"gain_db":3,"bandwidth_octaves":1}]}]})",
        R"({"v":1,"id":7,"cmd":"load_preset","preset":"neutral"})",
        R"({"v":1,"id":8,"cmd":"get_ticket","ticket":1})",
        R"({"v":1,"id":"s","cmd":"set_parameters","changes":[{"param":"reverb.room_size","value":1.1}],"allow_reconfigure":false})",
        R"({"v":1,"id":9,"cmd":"adopt_preset","label":{"source":"custom","id":"0123456789abcdef0123456789abcdef","name":"A","revision":1}})",
        R"({"v":1,"id":10,"cmd":"detach_preset","preset_id":"0123456789abcdef0123456789abcdef"})",
    };
    {
        // A complete load_config request.
        json::Value req = json::Value::object();
        req.set("v", 1);
        req.set("id", 11);
        req.set("cmd", "load_config");
        req.set("parameters", config_json(r.ctl.desired()));
        json::Value label = json::Value::object();
        label.set("source", "custom");
        label.set("id", "0123456789abcdef0123456789abcdef");
        label.set("name", "Fuzz");
        label.set("revision", 2);
        req.set("label", std::move(label));
        corpus.push_back(req.dump());
    }
    std::mt19937 rng(777);
    const std::string alphabet = "{}[]\",:0123456789.-+eEtrufalsn \\u\x01\xff\xc3\xa9vidcmhpg_";
    int total = 0, answered = 0, deferred_n = 0, well_formed = 0, roundtrip = 0;
    for (int i = 0; i < 200000; ++i) {
        std::string s = corpus[rng() % corpus.size()];
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int k = 0; k < edits && !s.empty(); ++k) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 5) {
            case 0: s[at] = alphabet[rng() % alphabet.size()]; break;
            case 1: s.insert(at, 1, alphabet[rng() % alphabet.size()]); break;
            case 2: s.erase(at, 1); break;
            case 3: s.resize(at); break;
            case 4: s.insert(at, s.substr(rng() % s.size(), rng() % 16)); break;
            }
        }
        ++total;
        const ClientId client = 1 + static_cast<ClientId>(i % 8);
        std::optional<std::string> resp = r.proto.handle_request(client, s);
        if (!resp) {
            ++deferred_n;
            r.block();
            r.ctl.tick();
            r.proto.flush_waiters();
            auto& d = r.done[client];
            if (d.empty())
                continue;
            resp = d.back();
            d.clear();
        }
        ++answered;
        json::Value v;
        json::ParseError e;
        if (json::parse(*resp, v, e) && v.is_object() && v.find("v") != nullptr && v.find("v")->as_number() == 1
            && v.find("ok") != nullptr && v.find("ok")->is_bool()
            && (v.find("ok")->as_bool() ? v.find("result") != nullptr : v.find("error") != nullptr)) {
            ++well_formed;
            if (v.dump() == *resp)
                ++roundtrip;
        }
        if (i % 512 == 0) {
            r.block();
            r.ctl.tick();
        }
    }
    check(answered == total, "fuzz: every one of 200 000 mutated requests answered exactly once");
    check(well_formed == total && roundtrip == total, "fuzz: every response is a well-formed v1 object and round-trips");
    std::cout << "  fuzz: " << total << " requests, " << deferred_n << " deferred (accepted)\n";
}

} // namespace

// v1.1: effect switches through the protocol (live, ticketed, reported in
// get_status "stages"; booleans only; latency unchanged).
void effect_switches()
{
    Rig r;
    const json::Value all = r.call(R"({"v":1,"cmd":"get_parameters"})");
    const json::Value* params = all.find("result")->find("parameters");
    bool meta = params != nullptr;
    int switches = 0;
    for (const json::Value& o : params != nullptr ? params->items() : std::vector<json::Value>{}) {
        const std::string id = o.find("id")->as_string();
        if (id.size() > 8 && id.substr(id.size() - 8) == ".enabled") {
            ++switches;
            meta = meta && o.find("type")->as_string() == "boolean" && o.find("default")->is_bool()
                   && o.find("default")->as_bool() && o.find("value")->as_bool() && o.find("min") == nullptr
                   && o.find("class")->as_string() == "live_ramped" && o.find("ramp_ms")->as_number() == 20.0;
        }
    }
    check(meta && switches == 5, "get_parameters: five *.enabled switches, boolean, default true, live_ramped 20 ms");

    // Separate left/right outputs: the chain refuses aliased channels.
    std::vector<float> in(256, 0.1F), out_l(256), out_r(256);
    auto audio = [&] {
        static_cast<void>(r.bridge.process(PortBuffer{in.data(), 256}, PortBuffer{in.data(), 256},
                                           PortBuffer{out_l.data(), 256}, PortBuffer{out_r.data(), 256}, 256, 1,
                                           48000));
    };
    auto stage = [&](const char* key) {
        const json::Value s = r.call(R"({"v":1,"cmd":"get_status"})");
        const json::Value* st = s.find("result")->find("stages");
        const json::Value* e = st != nullptr ? st->find(key) : nullptr;
        if (e == nullptr)
            return std::string("missing");
        return std::string(e->find("enabled")->as_bool() ? "1:" : "0:") + e->find("state")->as_string();
    };
    check(stage("equalizer") == "1:on" && stage("clarity") == "1:on" && stage("surround") == "1:on"
              && stage("reverb") == "1:on" && stage("limiter") == "1:on",
          "get_status: stages {equalizer, clarity, surround, reverb, limiter} all on");

    static_cast<void>(r.call(R"({"v":1,"cmd":"set_parameters","changes":[{"param":"limiter.enabled","value":false}]})"));
    for (int i = 0; i < 12; ++i) {   // 12 x 256 frames > the 20 ms crossfade
        audio();
        r.ctl.tick();
    }
    const json::Value t = r.call(R"({"v":1,"cmd":"get_ticket","ticket":1})");
    const json::Value status = r.call(R"({"v":1,"cmd":"get_status"})");
    check(state_of(t) == "applied" && stage("limiter") == "0:off"
              && status.find("result")->find("latency_samples")->as_number() == 751
              && status.find("result")->find("preset_modified")->as_bool(),
          "set limiter.enabled=false: applied live, state off, latency still 751, preset modified");
    static_cast<void>(r.call(R"({"v":1,"cmd":"set_parameters","changes":[{"param":"limiter.enabled","value":true}]})"));
    audio();
    r.ctl.tick();
    const std::string turning = stage("limiter");
    for (int i = 0; i < 12; ++i) {
        audio();
        r.ctl.tick();
    }
    check(turning == "1:turning_on" && stage("limiter") == "1:on",
          "set limiter.enabled=true: turning_on (re-arm, warm-up, crossfade), then on");

    const json::Value num = r.call(R"({"v":1,"cmd":"set_parameters","changes":[{"param":"reverb.enabled","value":0}]})");
    const json::Value str = r.call(R"({"v":1,"cmd":"set_parameters","changes":[{"param":"reverb.enabled","value":"off"}]})");
    check(code(num) == "invalid_value" && code(str) == "invalid_value" && stage("reverb") == "1:on",
          "a switch given as a number or a string: invalid_value, nothing changed");

    // Several switches in one request: all or nothing, one ticket.
    static_cast<void>(r.call(
        R"({"v":1,"cmd":"set_parameters","changes":[{"param":"clarity.enabled","value":false},{"param":"surround.enabled","value":false}]})"));
    for (int i = 0; i < 12; ++i) {
        audio();
        r.ctl.tick();
    }
    check(stage("clarity") == "0:off" && stage("surround") == "0:off",
          "two switches in one request: both applied");
}

int main()
{
    commands();
    effect_switches();
    readiness_status();
    deferred();
    identity();
    metadata_matches_validation();
    presets_m17();
    fuzz();
    return ciayn::test::finish("protocol");
}
