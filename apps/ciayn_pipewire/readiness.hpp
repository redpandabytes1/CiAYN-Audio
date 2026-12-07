// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Readiness R1/R2 of the smart-mode engine (M19), PipeWire-free: evaluated
// on the main loop from the registry's node and link globals.
//
//   R1  the engine's capture stream is linked from the gate (its monitor)
//   R2  the engine's output stream is linked to a real sink: an Audio/Sink
//       that is not the gate
//
// R3 (prepared at the graph rate) and R4 (the output latch) live in the
// StereoBridge. The output is enabled only while R1 and R2 hold.

#include <cstdint>
#include <map>
#include <string>

namespace ciayn::app::readiness {

struct NodeInfo {
    std::string name;
    std::string media_class;
};

struct LinkInfo {
    std::uint32_t output_node{0};
    std::uint32_t input_node{0};
};

struct Graph {
    std::map<std::uint32_t, NodeInfo> nodes;
    std::map<std::uint32_t, LinkInfo> links;
};

struct Routes {
    bool capture{false};          // R1
    bool output{false};           // R2
    std::uint32_t gate{0};        // the gate node R1 was found on (0: none)
    std::uint32_t sink{0};        // the sink R2 was found on (0: none)
};

inline constexpr std::uint32_t kNoNode = 0xffffffffU;   // SPA_ID_INVALID

// capture_node / output_node: the engine streams' node ids (kNoNode while
// not connected).
Routes evaluate(const Graph& graph, std::uint32_t capture_node, std::uint32_t output_node);

// Text for logs and STATUS=: "ready", or what is missing.
std::string describe(const Routes& routes, bool prepared, bool audio_seen);

} // namespace ciayn::app::readiness
