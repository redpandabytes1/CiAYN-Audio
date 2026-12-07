// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// One live parameter update for the audio thread (M15).
//
// Trivially copyable POD carried through the SPSC queue. All values are
// final, derived quantities computed on the control thread with the same
// helpers that prepare() uses; the audio thread only copies them into its
// runtime state and starts ramps. Applying an update never allocates,
// locks or blocks.

#include <array>
#include <cstdint>
#include <type_traits>

namespace ciayn::dsp {

enum class LiveTarget : std::uint16_t {
    none = 0,
    // MasterLimiter
    limiter_ceiling,          // v[0] = linear ceiling (ramped 50 ms)
    limiter_release,          // v[0] = release coefficient alpha
    limiter_output,           // v1.1: v[0] = left factor, v[1] = right factor
                              // (output gain x balance, ramped 20 ms, applied
                              // before the peak detector)
    // DifferentialSurround
    surround_width,           // v[0] = width (ramped 20 ms)
    surround_depth,           // v[0] = depth, v[1..8] = all-pass coefficients
                              // (interpolated per sample over 50 ms)
    // ClarityEnhancer
    clarity_boosts,           // v[0] = presence_max, v[1] = detail_max (ramped 20 ms)
    clarity_detector,         // v[0] = threshold dB, v[1] = attack coef, v[2] = release coef
    // StereoReverb
    reverb_mix,               // v[0] = wet, v[1] = dry, v[2] = width (ramped 20 ms)
    reverb_decay,             // v[0..7] = feedback gains g_i, v[8..15] = damping a_i
                              // (interpolated over 100 ms)
    // FirEqualizer
    eq_switch,                // v[0] = slot index, v[1] = slot generation (20 ms crossfade)
    // AudioProcessorChain (v1.1)
    stage_enable,             // v[0] = stage index (EffectStage), v[1] = 1 on / 0 off
                              // (re-arm, warm-up, 20 ms crossfade)
    // DifferentialSurround (v1.1)
    surround_extra,           // v[0] = side delay ms, v[1] = reverse (0/1),
                              // v[2] = wet/dry mix, v[3] = LP cutoff Hz (0 = off)
};

struct LiveUpdate {
    static constexpr std::size_t max_values = 16;

    LiveTarget target{LiveTarget::none};
    std::array<double, max_values> v{};
};

static_assert(std::is_trivially_copyable_v<LiveUpdate>);

// Ramp / crossfade lengths of the live parameter classes.
inline constexpr double limiter_ceiling_ramp_ms = 50.0;
inline constexpr double surround_width_ramp_ms = 20.0;
inline constexpr double surround_depth_ramp_ms = 50.0;
inline constexpr double clarity_boost_ramp_ms = 20.0;
inline constexpr double reverb_mix_ramp_ms = 20.0;
inline constexpr double reverb_decay_ramp_ms = 100.0;
inline constexpr double eq_crossfade_ms = 20.0;
inline constexpr double limiter_output_ramp_ms = 20.0;
inline constexpr double surround_extra_ramp_ms = 20.0;   // delay, reverse, mix, LP on/off
inline constexpr double surround_lp_ramp_ms = 50.0;      // LP cutoff (log domain)

} // namespace ciayn::dsp
