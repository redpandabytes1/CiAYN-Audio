#pragma once

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/secure_dir.hpp>

#include <string>

namespace ciayn::app {

// Runs ciayn-audio as a WirePlumber smart filter (Milestone 13):
// a capture stream with media.class Audio/Sink (main node) and a playback
// stream (Stream/Output/Audio) sharing node.link-group, filter.smart = true.
//
// smart_target: optional JSON object for filter.smart.target (tests);
// nullptr = targetless (follows the default sink).
//
// endpoint: an open control endpoint (runtime control, M15) or a closed one
// (control disabled); control_path is its path for status reports.
//
// Called after pw_init(); returns the process exit status.
int run_smart_filter(backend::Preset preset, const char* smart_target, control::ControlEndpoint endpoint,
                     std::string control_path);

} // namespace ciayn::app
