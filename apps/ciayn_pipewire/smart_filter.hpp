// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/secure_dir.hpp>
#include <ciayn/presets/startup.hpp>

#include <string>

namespace ciayn::app {

// Runs ciayn-audio as a WirePlumber smart filter (Milestone 13, gate
// topology since Milestone 19): the lingering gate (an Audio/Sink, main node,
// ensured first), a capture stream on the gate monitor and a playback stream
// (Stream/Output/Audio) in the gate's node.link-group, filter.smart = true.
//
// smart_target: optional JSON object for filter.smart.target of the gate and
// the output (tests); nullptr = targetless (follows the default sink).
//
// endpoint: an open control endpoint (runtime control, M15) or a closed one
// (control disabled); control_path is its path for status reports.
//
// start: the resolved start-up configuration (M17), stored into the chain
// before any stream exists.
//
// Called after pw_init(); returns the process exit status.
int run_smart_filter(presets::StartupLoad start, const char* smart_target, control::ControlEndpoint endpoint,
                     std::string control_path);

} // namespace ciayn::app
