// Protocol v1 handler (M15 §2.1) without sockets: request validation, id
// echo, every command, deferred answers (terminal before 250 ms, or pending
// at 250 ms), get_ticket states, waiter cleanup on disconnect/shutdown, and
// 200 000 mutated requests: every one gets exactly one well-formed v1
// response that round-trips through the JSON parser (run under ASan/UBSan
// in the sanitizer build).

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/protocol.hpp>

#include "test_check.hpp"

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
    check(is_ok(p) && p.find("result")->find("parameters")->items().size() == 21, "get_parameters: 21 entries");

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

void fuzz()
{
    Rig r;
    const std::vector<std::string> corpus = {
        R"({"v":1,"id":1,"cmd":"hello"})",
        R"({"v":1,"id":2,"cmd":"get_status"})",
        R"({"v":1,"id":3,"cmd":"get_parameters"})",
        R"({"v":1,"id":4,"cmd":"set_parameters","changes":[{"param":"limiter.ceiling_db","value":-3}]})",
        R"({"v":1,"id":5,"cmd":"set_parameters","changes":[{"param":"surround.width","value":1.2},{"param":"clarity.attack_ms","value":5}]})",
        R"({"v":1,"id":6,"cmd":"set_parameters","changes":[{"param":"equalizer.bands","value":[{"frequency_hz":1000,"gain_db":3,"bandwidth_octaves":1}]}]})",
        R"({"v":1,"id":7,"cmd":"load_preset","preset":"neutral"})",
        R"({"v":1,"id":8,"cmd":"get_ticket","ticket":1})",
        R"({"v":1,"id":"s","cmd":"set_parameters","changes":[{"param":"reverb.room_size","value":1.1}],"allow_reconfigure":false})",
    };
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

int main()
{
    commands();
    deferred();
    fuzz();
    return ciayn::test::finish("protocol");
}
