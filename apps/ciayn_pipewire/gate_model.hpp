// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The CiAYN gate (Milestone 19), PipeWire-free part: properties, identity
// and the ensure plan. The gate is a server-owned (object.linger) null audio
// sink, the main node of the "ciayn-audio" smart filter. Applications are
// linked into it; the engine captures its monitor. While no engine runs the
// gate stays in place and applications are captured into silence (fail
// closed) instead of being linked directly to the output.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ciayn::app::gate {

inline constexpr const char* kName = "ciayn-audio-sink";
inline constexpr const char* kLinkGroup = "ciayn-audio";
inline constexpr const char* kDescription = "CiAYN Audio Enhancer";

using Props = std::map<std::string, std::string>;

// Node properties of a new gate (for the "adapter" factory). smart_target is
// the optional filter.smart.target JSON (tests).
std::vector<std::pair<std::string, std::string>> properties(const std::string& instance,
                                                            const std::optional<std::string>& smart_target);

// A node as listed from the registry (info properties).
struct Node {
    std::uint32_t id{0};
    std::uint64_t serial{0};
    Props props;
};

bool is_gate(const Props& props);
// A gate with the expected identity (name, class, smart filter, group, instance).
bool valid(const Props& props);
// The gate's filter.smart.target ("" when targetless).
std::string target_of(const Props& props);

struct Plan {
    std::optional<std::uint32_t> keep;     // the gate to keep (oldest serial with the wanted target)
    std::vector<std::uint32_t> destroy;    // every other gate
    bool create{false};                     // no usable gate: create one
};

// What `--gate ensure` does with the gates found: keep the oldest valid gate
// whose target matches, destroy every other gate (duplicates, invalid ones,
// or gates for another target), create one when none is kept.
Plan plan_ensure(const std::vector<Node>& gates, const std::optional<std::string>& smart_target);

// A random 128-bit instance id (32 lowercase hex digits).
std::string new_instance();

// ---- connecting to PipeWire (bounded retry) -----------------------------
//
// `--gate ensure` may start the moment systemd has started PipeWire, before
// its socket listens (a PipeWire restart without socket activation). That
// is transient and is retried with a bounded backoff. Anything else is a
// genuine failure and is reported at once: the gate unit then fails, and
// WirePlumber and the engine (Requires= / After= the gate) do not start, so
// applications are never routed before the gate is verified.

enum class Failure {
    none,                 // connected and synced
    server_unavailable,   // transient: no socket yet, nobody listening, or gone before any change
    genuine,              // anything else: never retried
};

// One connection attempt, before any gate change was sent:
//   connected        pw_context_connect returned a core
//   connect_errno    errno when it did not (0 otherwise). libpipewire's
//                    native protocol reports every socket-level failure
//                    (no socket, nobody listening) as EHOSTDOWN, so a server
//                    that never comes up fails after the budget, not at once.
//   synced           the initial roundtrip completed without error
//   disconnected     the core reported a lost connection (core error
//                    EPIPE / ECONNRESET / ENOTCONN)
//   timed_out        the server accepted but did not answer in time
// A timeout is genuine: a server that accepts but does not answer is not
// "starting", and retrying would hide a hung server.
Failure classify_connect(bool connected, int connect_errno, bool synced, bool disconnected, bool timed_out);

// A disconnect after a create / destroy was sent: genuine (the result of the
// change is unknown; the unit fails closed).
inline Failure classify_after_change() { return Failure::genuine; }

struct Backoff {
    int initial_ms{50};
    int factor{2};
    int max_ms{1000};
    int budget_ms{10000};   // total time spent waiting, bounded
};

// The delay before retry number `attempt` (1 = after the first failure),
// given the time already spent; nullopt when the budget would be exceeded.
std::optional<int> next_delay(const Backoff& backoff, int attempt, int elapsed_ms);

} // namespace ciayn::app::gate
