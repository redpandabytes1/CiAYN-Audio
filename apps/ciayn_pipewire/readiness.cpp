// SPDX-License-Identifier: GPL-3.0-or-later
#include "readiness.hpp"

#include "gate_model.hpp"

namespace ciayn::app::readiness {

namespace {

bool is_gate(const NodeInfo& n)
{
    return n.name == gate::kName && n.media_class == "Audio/Sink";
}

bool is_real_sink(const NodeInfo& n)
{
    return (n.media_class == "Audio/Sink" || n.media_class == "Audio/Duplex") && n.name != gate::kName;
}

} // namespace

Routes evaluate(const Graph& graph, std::uint32_t capture_node, std::uint32_t output_node)
{
    Routes r;
    if (capture_node == kNoNode && output_node == kNoNode)
        return r;
    for (const auto& [id, link] : graph.links) {
        static_cast<void>(id);
        const auto from = graph.nodes.find(link.output_node);
        const auto to = graph.nodes.find(link.input_node);
        if (from == graph.nodes.end() || to == graph.nodes.end())
            continue;
        if (capture_node != kNoNode && link.input_node == capture_node && is_gate(from->second)) {
            r.capture = true;
            r.gate = link.output_node;
        }
        if (output_node != kNoNode && link.output_node == output_node && is_real_sink(to->second)) {
            r.output = true;
            r.sink = link.input_node;
        }
    }
    return r;
}

std::string describe(const Routes& routes, bool prepared, bool audio_seen)
{
    std::string missing;
    const auto add = [&missing](const char* what) {
        missing += missing.empty() ? "" : ", ";
        missing += what;
    };
    if (!routes.capture)
        add("capture not linked to the gate");
    if (!routes.output)
        add("output not linked to a sink");
    if (audio_seen && !prepared)
        add("not prepared at the graph rate");
    return missing.empty() ? std::string(audio_seen ? "ready" : "ready (idle)") : "waiting: " + missing;
}

} // namespace ciayn::app::readiness
