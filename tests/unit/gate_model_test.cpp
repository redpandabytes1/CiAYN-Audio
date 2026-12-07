// SPDX-License-Identifier: GPL-3.0-or-later
// Gate model (M19): properties, identity checks and the ensure plan.

#include "../../apps/ciayn_pipewire/gate_model.hpp"
#include "test_check.hpp"

#include <cerrno>
#include <set>
#include <vector>

using ciayn::test::check;
namespace gate = ciayn::app::gate;

namespace {

gate::Props to_map(const std::vector<std::pair<std::string, std::string>>& v)
{
    gate::Props m;
    for (const auto& [k, val] : v)
        m[k] = val;
    return m;
}

gate::Node node(std::uint32_t id, std::uint64_t serial, gate::Props p)
{
    return {id, serial, std::move(p)};
}

const std::string kInst = "0123456789abcdef0123456789abcdef";

} // namespace

int main()
{
    // ---- properties ------------------------------------------------------
    const auto p = to_map(gate::properties(kInst, std::nullopt));
    check(p.at("factory.name") == "support.null-audio-sink", "gate: null audio sink factory");
    check(p.at("node.name") == "ciayn-audio-sink", "gate: node name kept from M13");
    check(p.at("media.class") == "Audio/Sink", "gate: Audio/Sink");
    check(p.at("object.linger") == "true", "gate: lingers after its creator exits");
    check(p.at("filter.smart") == "true" && p.at("filter.smart.name") == "ciayn-audio", "gate: smart filter");
    check(p.at("node.link-group") == "ciayn-audio", "gate: link group shared with the engine output");
    check(p.at("ciayn.gate") == "1" && p.at("ciayn.gate.instance") == kInst, "gate: marker and instance");
    check(p.at("audio.position") == "[ FL FR ]", "gate: stereo FL FR");
    check(p.count("filter.smart.target") == 0, "gate: targetless by default");
    check(p.count("node.dont-fallback") == 0 && p.count("priority.session") == 0,
          "gate: no priority (never becomes the default sink by itself)");
    const auto pt = to_map(gate::properties(kInst, std::string("{ \"node.name\": \"x\" }")));
    check(pt.at("filter.smart.target") == "{ \"node.name\": \"x\" }", "gate: optional smart target");

    // ---- identity --------------------------------------------------------
    check(gate::is_gate(p) && gate::valid(p), "valid: own properties");
    check(gate::valid(pt) && gate::target_of(pt) == "{ \"node.name\": \"x\" }", "valid: target read back");
    gate::Props bad = p;
    bad["node.link-group"] = "other";
    check(gate::is_gate(bad) && !gate::valid(bad), "valid: wrong link group rejected");
    bad = p;
    bad["ciayn.gate.instance"] = "not-hex";
    check(!gate::valid(bad), "valid: malformed instance rejected");
    bad = p;
    bad["media.class"] = "Audio/Source";
    check(!gate::valid(bad), "valid: wrong class rejected");
    bad = p;
    bad.erase("ciayn.gate");
    check(!gate::is_gate(bad) && !gate::valid(bad), "is_gate: marker required (an M13 node is not a gate)");

    // ---- ensure plan -----------------------------------------------------
    {
        const auto plan = gate::plan_ensure({}, std::nullopt);
        check(plan.create && !plan.keep && plan.destroy.empty(), "plan: none -> create");
    }
    {
        const auto plan = gate::plan_ensure({node(40, 9, p)}, std::nullopt);
        check(!plan.create && plan.keep == 40u && plan.destroy.empty(), "plan: one valid -> keep, nothing else");
    }
    {
        // Duplicates: the oldest serial is kept, regardless of listing order.
        const auto plan = gate::plan_ensure({node(52, 30, p), node(41, 12, p), node(60, 31, p)}, std::nullopt);
        check(plan.keep == 41u && !plan.create, "plan: duplicates -> oldest serial kept");
        const std::set<std::uint32_t> d(plan.destroy.begin(), plan.destroy.end());
        check(d == std::set<std::uint32_t>{52, 60}, "plan: duplicates -> the others destroyed");
    }
    {
        gate::Props invalid = p;
        invalid["node.link-group"] = "x";
        const auto plan = gate::plan_ensure({node(10, 1, invalid), node(11, 2, p)}, std::nullopt);
        check(plan.keep == 11u && plan.destroy == std::vector<std::uint32_t>{10}, "plan: invalid older gate destroyed");
    }
    {
        const auto plan = gate::plan_ensure({node(10, 1, pt)}, std::nullopt);
        check(plan.create && plan.destroy == std::vector<std::uint32_t>{10},
              "plan: gate for another target -> recreated (fails closed meanwhile)");
        const auto plan2 = gate::plan_ensure({node(10, 1, p)}, std::string("{ \"node.name\": \"x\" }"));
        check(plan2.create && plan2.destroy.size() == 1, "plan: targetless gate, target wanted -> recreated");
    }

    // ---- instance ids ----------------------------------------------------
    const std::string a = gate::new_instance();
    const std::string b = gate::new_instance();
    gate::Props pa = to_map(gate::properties(a, std::nullopt));
    check(a.size() == 32 && gate::valid(pa), "instance: 32 hex digits, accepted by valid()");
    check(a != b, "instance: random");

    // ---- connecting: transient vs genuine (bounded retry) ----------------
    using F = gate::Failure;
    check(gate::classify_connect(true, 0, true, false, false) == F::none, "connect: connected and synced -> none");
    check(gate::classify_connect(false, EHOSTDOWN, false, false, false) == F::server_unavailable,
          "connect: libpipewire's 'no server reachable' (EHOSTDOWN) -> transient");
    check(gate::classify_connect(false, ENOENT, false, false, false) == F::server_unavailable,
          "connect: no socket yet (ENOENT) -> transient");
    check(gate::classify_connect(false, ECONNREFUSED, false, false, false) == F::server_unavailable,
          "connect: nobody listening (ECONNREFUSED) -> transient");
    check(gate::classify_connect(false, EAGAIN, false, false, false) == F::server_unavailable,
          "connect: EAGAIN -> transient");
    check(gate::classify_connect(false, EACCES, false, false, false) == F::genuine,
          "connect: permission denied (EACCES) -> genuine, not retried");
    check(gate::classify_connect(false, 0, false, false, false) == F::genuine,
          "connect: failure without errno -> genuine");
    check(gate::classify_connect(true, 0, false, true, false) == F::server_unavailable,
          "connect: server gone during the initial sync, before any change -> transient");
    check(gate::classify_connect(true, 0, false, false, true) == F::genuine,
          "connect: server accepts but does not answer (timeout) -> genuine, not retried");
    check(gate::classify_connect(true, 0, false, false, false) == F::genuine,
          "connect: protocol error during the initial sync -> genuine");
    check(gate::classify_connect(true, 0, true, true, false) == F::server_unavailable,
          "connect: synced, then disconnected before any change -> transient");
    check(gate::classify_after_change() == F::genuine, "after a gate change: any failure is genuine");

    {
        const gate::Backoff b;
        std::vector<int> delays;
        int elapsed = 0;
        int attempt = 1;
        while (const auto d = gate::next_delay(b, attempt, elapsed)) {
            delays.push_back(*d);
            elapsed += *d;
            ++attempt;
            if (attempt > 1000)
                break;
        }
        check(delays.size() >= 6 && delays[0] == 50 && delays[1] == 100 && delays[2] == 200 && delays[3] == 400
                  && delays[4] == 800 && delays[5] == 1000,
              "backoff: 50, 100, 200, 400, 800, then capped at 1000 ms");
        bool capped = true;
        for (const int d : delays)
            capped = capped && d > 0 && d <= 1000;
        check(capped, "backoff: every delay within (0, 1000] ms");
        check(elapsed <= b.budget_ms && elapsed > b.budget_ms - 1000, "backoff: total wait within the 10 s budget");
        check(delays.size() <= 20 && attempt < 1000, "backoff: bounded number of attempts (no indefinite retry)");
        check(!gate::next_delay(b, 3, b.budget_ms), "backoff: nothing once the budget is spent");
        check(!gate::next_delay(b, 0, 0), "backoff: attempt numbers start at 1");
    }

    return ciayn::test::finish("gate model");
}
