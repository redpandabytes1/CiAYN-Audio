#pragma once

#include <ciayn/backend/stereo_bridge.hpp>

namespace ciayn::app {

// Runs ciayn-audio as a WirePlumber smart filter (Milestone 13):
// a capture stream with media.class Audio/Sink (main node) and a playback
// stream (Stream/Output/Audio) sharing node.link-group, filter.smart = true.
//
// smart_target: optional JSON object for filter.smart.target (tests);
// nullptr = targetless (follows the default sink).
//
// Called after pw_init(); returns the process exit status.
int run_smart_filter(backend::Preset preset, const char* smart_target);

} // namespace ciayn::app
