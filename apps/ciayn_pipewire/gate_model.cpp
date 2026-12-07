// SPDX-License-Identifier: GPL-3.0-or-later
#include "gate_model.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <random>

namespace ciayn::app::gate {

namespace {

std::string get(const Props& p, const char* key)
{
    const auto it = p.find(key);
    return it == p.end() ? std::string{} : it->second;
}

bool is_hex32(const std::string& s)
{
    return s.size() == 32
           && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

} // namespace

std::vector<std::pair<std::string, std::string>> properties(const std::string& instance,
                                                            const std::optional<std::string>& smart_target)
{
    std::vector<std::pair<std::string, std::string>> p = {
        {"factory.name", "support.null-audio-sink"},
        {"node.name", kName},
        {"node.description", kDescription},
        {"media.class", "Audio/Sink"},
        {"audio.position", "[ FL FR ]"},
        {"monitor.channel-volumes", "true"},
        {"node.virtual", "true"},
        {"node.link-group", kLinkGroup},
        {"filter.smart", "true"},
        {"filter.smart.name", kLinkGroup},
        // Server-owned: the gate outlives the client that created it, so
        // applications stay captured into silence while no engine runs.
        {"object.linger", "true"},
        {"ciayn.gate", "1"},
        {"ciayn.gate.instance", instance},
    };
    if (smart_target)
        p.emplace_back("filter.smart.target", *smart_target);
    return p;
}

bool is_gate(const Props& props)
{
    return get(props, "ciayn.gate") == "1";
}

bool valid(const Props& props)
{
    return is_gate(props) && get(props, "node.name") == kName && get(props, "media.class") == "Audio/Sink"
           && get(props, "filter.smart") == "true" && get(props, "node.link-group") == kLinkGroup
           && is_hex32(get(props, "ciayn.gate.instance"));
}

std::string target_of(const Props& props)
{
    return get(props, "filter.smart.target");
}

Plan plan_ensure(const std::vector<Node>& gates, const std::optional<std::string>& smart_target)
{
    std::vector<Node> sorted = gates;
    std::sort(sorted.begin(), sorted.end(), [](const Node& a, const Node& b) {
        return a.serial != b.serial ? a.serial < b.serial : a.id < b.id;
    });
    const std::string wanted = smart_target.value_or("");
    Plan plan;
    for (const Node& n : sorted) {
        if (!plan.keep && valid(n.props) && target_of(n.props) == wanted)
            plan.keep = n.id;
        else
            plan.destroy.push_back(n.id);
    }
    plan.create = !plan.keep;
    return plan;
}

Failure classify_connect(bool connected, int connect_errno, bool synced, bool disconnected, bool timed_out)
{
    if (connected && synced && !disconnected && !timed_out)
        return Failure::none;
    if (!connected)
        return (connect_errno == EHOSTDOWN || connect_errno == ENOENT || connect_errno == ECONNREFUSED
                || connect_errno == EAGAIN)
                   ? Failure::server_unavailable
                   : Failure::genuine;
    if (timed_out)
        return Failure::genuine;
    return disconnected ? Failure::server_unavailable : Failure::genuine;
}

std::optional<int> next_delay(const Backoff& backoff, int attempt, int elapsed_ms)
{
    if (attempt < 1 || backoff.initial_ms <= 0 || backoff.factor < 1)
        return std::nullopt;
    long long delay = backoff.initial_ms;
    for (int i = 1; i < attempt && delay < backoff.max_ms; ++i)
        delay *= backoff.factor;
    if (delay > backoff.max_ms)
        delay = backoff.max_ms;
    if (elapsed_ms + delay > backoff.budget_ms)
        return std::nullopt;
    return static_cast<int>(delay);
}

std::string new_instance()
{
    unsigned char bytes[16]{};
    bool ok = false;
    if (std::ifstream urandom("/dev/urandom", std::ios::binary); urandom)
        ok = static_cast<bool>(urandom.read(reinterpret_cast<char*>(bytes), sizeof(bytes)));
    if (!ok) {
        std::random_device rd;
        for (auto& b : bytes)
            b = static_cast<unsigned char>(rd());
    }
    std::string out;
    char hex[3];
    for (const unsigned char b : bytes) {
        std::snprintf(hex, sizeof(hex), "%02x", b);
        out += hex;
    }
    return out;
}

} // namespace ciayn::app::gate
