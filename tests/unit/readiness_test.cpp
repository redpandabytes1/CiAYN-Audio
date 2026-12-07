// SPDX-License-Identifier: GPL-3.0-or-later
// Readiness R1/R2 (M19): evaluated from node and link globals.

#include "../../apps/ciayn_pipewire/readiness.hpp"
#include "test_check.hpp"

using ciayn::test::check;
namespace rd = ciayn::app::readiness;

namespace {

constexpr std::uint32_t kGate = 30, kCap = 40, kOut = 41, kSink = 50, kAlt = 51, kApp = 60, kRec = 70;

rd::Graph base()
{
    rd::Graph g;
    g.nodes[kGate] = {"ciayn-audio-sink", "Audio/Sink"};
    g.nodes[kCap] = {"ciayn-audio-capture", "Stream/Input/Audio"};
    g.nodes[kOut] = {"ciayn-audio-output", "Stream/Output/Audio"};
    g.nodes[kSink] = {"alsa_output.pci", "Audio/Sink"};
    g.nodes[kAlt] = {"bluez_output.x", "Audio/Sink"};
    g.nodes[kApp] = {"firefox", "Stream/Output/Audio"};
    g.nodes[kRec] = {"recorder", "Stream/Input/Audio"};
    return g;
}

} // namespace

int main()
{
    rd::Graph g = base();
    check(!rd::evaluate(g, kCap, kOut).capture && !rd::evaluate(g, kCap, kOut).output, "no links: R1 and R2 false");

    // Two links per route (FL/FR); R1 from the gate monitor.
    g.links[1] = {kGate, kCap};
    g.links[2] = {kGate, kCap};
    auto r = rd::evaluate(g, kCap, kOut);
    check(r.capture && r.gate == kGate && !r.output, "R1: capture linked from the gate");

    g.links[3] = {kOut, kSink};
    r = rd::evaluate(g, kCap, kOut);
    check(r.capture && r.output && r.sink == kSink, "R2: output linked to a real sink");
    check(rd::describe(r, true, true) == "ready", "describe: ready");
    check(rd::describe(r, false, false) == "ready (idle)", "describe: ready (idle) before any audio");
    check(rd::describe(r, false, true).find("not prepared") != std::string::npos, "describe: R3 missing");

    // The output linked back into the gate is not R2 (a loop, never real).
    rd::Graph loop = base();
    loop.links[1] = {kGate, kCap};
    loop.links[3] = {kOut, kGate};
    r = rd::evaluate(loop, kCap, kOut);
    check(r.capture && !r.output, "R2: output into the gate does not count");

    // The capture linked from something else (fallback to a device monitor
    // or another stream) is not R1.
    rd::Graph other = base();
    other.links[1] = {kSink, kCap};
    other.links[2] = {kApp, kCap};
    other.links[3] = {kOut, kAlt};
    r = rd::evaluate(other, kCap, kOut);
    check(!r.capture && r.output && r.sink == kAlt, "R1: capture from a non-gate node does not count");

    // Output into a stream (recorder) is not a sink.
    rd::Graph rec = base();
    rec.links[1] = {kGate, kCap};
    rec.links[3] = {kOut, kRec};
    check(!rd::evaluate(rec, kCap, kOut).output, "R2: output into a capture stream does not count");

    // A dangling link (node removed first) is ignored.
    g.nodes.erase(kSink);
    check(!rd::evaluate(g, kCap, kOut).output, "R2: link to a removed node ignored");

    // Unconnected streams.
    rd::Graph full = base();
    full.links[1] = {kGate, kCap};
    full.links[3] = {kOut, kSink};
    r = rd::evaluate(full, rd::kNoNode, rd::kNoNode);
    check(!r.capture && !r.output, "unconnected streams: nothing holds");
    r = rd::evaluate(full, rd::kNoNode, kOut);
    check(!r.capture && r.output, "capture not connected: R1 false");

    // Another node named like the gate but not a sink is not the gate.
    rd::Graph fake = base();
    fake.nodes[90] = {"ciayn-audio-sink", "Stream/Output/Audio"};
    fake.links[1] = {90, kCap};
    check(!rd::evaluate(fake, kCap, kOut).capture, "R1: a stream named like the gate is not the gate");

    return ciayn::test::finish("readiness");
}
