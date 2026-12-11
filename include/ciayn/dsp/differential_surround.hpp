// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/param_ramp.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ciayn::dsp {

struct DifferentialSurroundConfig {
    static constexpr double min_width = 0.0;
    static constexpr double max_width = 5.0;   // 1.2: was 2.0
    static constexpr double min_depth = 0.0;
    static constexpr double max_depth = 1.0;
    static constexpr double min_delay_ms = 0.0;
    static constexpr double max_delay_ms = 20.0;
    static constexpr double min_mix = 0.0;
    static constexpr double max_mix = 1.0;
    static constexpr double min_lp_cutoff_hz = 200.0;
    static constexpr double max_lp_cutoff_hz = 20000.0;
    static constexpr double lp_off = 0.0;                 // lp_cutoff_hz value meaning "off"
    static constexpr double max_lp_fraction = 0.45;       // cutoff < 0.45 x sample rate

    // Side gain: 0 = mono, 1 = unchanged, 5 = five times the side component.
    double width{1.0};

    // All-pass phase dispersion of the side component: 0 = none (exact
    // bypass of the all-pass network), 1 = maximum.
    double depth{0.0};

    // v1.1 (all defaults preserve the v1 sound exactly):
    // Delay of the processed side only, in milliseconds (whole samples).
    double delay_ms{0.0};
    // Inverts the processed side: swaps the left/right parts of the image,
    // the centre (mid) is unchanged.
    bool reverse{false};
    // Wet/dry of the side: 0 = the input unchanged, 1 = fully processed.
    double mix{1.0};
    // 2nd-order Butterworth low-pass on the processed side; 0 = off.
    double lp_cutoff_hz{0.0};
};

enum class SurroundError {
    none,
    sample_rate_invalid,
    width_invalid,
    depth_invalid,
    delay_invalid,
    mix_invalid,
    lp_cutoff_invalid,
    lp_cutoff_above_limit,
};

[[nodiscard]]
const char* to_string(SurroundError error) noexcept;

// Sample-rate-independent validation. Reports the first problem found.
[[nodiscard]]
SurroundError validate_config(const DifferentialSurroundConfig& config) noexcept;

// Mid/Side stereo spatial processor (v1).
//
// Per frame (double precision):
//   M  = 0.5 (L + R)              S = 0.5 (L - R)
//   S' = width * A_8( ... A_1(S))  (all-pass cascade, skipped at depth 0)
//   L_out = M + S'                R_out = M - S'
//
// The mid component is never processed, so L_out + R_out = L + R up to the
// final float rounding, and a mono input (S = 0) stays mono. The processor
// changes existing stereo differences only; it does not synthesise width
// from mono material.
//
// Each all-pass section is H(z) = (c + z^-1) / (1 + c z^-1), |c| <= 0.9999:
// unit magnitude, stable, one state variable.
//
// v1.1 extends the side path (the mid stays untouched, so L_out + R_out =
// L + R still holds for every setting):
//   S_d = S[n - D]                       side delay, D = round(delay_ms fs / 1000)
//   S_a = A_8(... A_1(S_d))              all-pass (as above)
//   S_f = S_a + l (LP(S_a) - S_a)        LP: TPT state-variable Butterworth,
//                                        l = 0..1 crossfades off <-> on
//   S_w = r * width * S_f                r = +1, or -1 with reverse
//   S'  = S + m (S_w - S)                m = wet/dry mix (dry = undelayed S)
// Delay changes crossfade two read taps over 20 ms; reverse, mix and the
// LP on/off ramp over 20 ms; the cutoff ramps in the log domain over
// 50 ms with the coefficients recomputed every 32 frames. At the defaults
// (delay 0, reverse off, mix 1, LP off) the v1 code path runs unchanged.
//
// At the default configuration (width 1, depth 0) process() is an exact
// bypass and does not touch the buffers.
//
// Threading: set_config(), prepare() and reset() run on a control thread
// while processing is stopped; live changes arrive through apply_live().
class DifferentialSurround final : public AudioProcessor {
public:
    static constexpr std::size_t section_count = 8;

    // Strict stability margin for every all-pass coefficient.
    static constexpr double max_abs_coefficient = 0.9999;

    // Full-depth break frequencies (Hz): 150 * 60^(i/7), i = 0..7,
    // each capped at 0.45 * sample rate.
    static constexpr double min_break_hz = 150.0;
    static constexpr double max_break_hz = 9000.0;

    // States below this magnitude (~ -600 dB) are flushed to zero to avoid
    // subnormal arithmetic. Deterministic per sample.
    static constexpr double flush_threshold = 1.0e-30;
    // LP cutoff coefficients are recomputed every this many frames while
    // the cutoff ramps.
    static constexpr std::uint32_t lp_update_interval = 32;


    explicit DifferentialSurround(DifferentialSurroundConfig config = {}) noexcept;

    // Validates and stores a configuration, applied at the next prepare().
    // On error the stored configuration is unchanged.
    [[nodiscard]]
    SurroundError set_config(const DifferentialSurroundConfig& config) noexcept;

    [[nodiscard]]
    const DifferentialSurroundConfig& config() const noexcept { return config_.get(); }

    // ---- derivation helper (shared by prepare() and live updates) ----
    // All-pass coefficients and break frequencies for `depth` at `sample_rate`.
    static void coefficients_for(double depth, std::uint32_t sample_rate,
                                 std::array<double, section_count>& coefficients,
                                 std::array<double, section_count>& break_hz) noexcept;

    // Real-time (audio thread, between blocks):
    //   surround_width: ramps the side gain over 20 ms;
    //   surround_depth: interpolates the eight all-pass coefficients
    //   linearly, per sample, to the target set (v[1..8], computed with
    //   coefficients_for() on the control thread) over the depth ramp time.
    //   Leaving depth 0 starts the all-pass chain from the depth-0
    //   coefficients (|c| = 0.9999, practically transparent); reaching
    //   depth 0 switches it off after the ramp. The bypass flag is
    //   re-evaluated only after every ramp has finished.
    //   break_frequencies() keeps reporting the prepared values.
    //   surround_extra (v1.1): delay (tap crossfade), reverse, mix, LP.
    void apply_live(const LiveUpdate& update) noexcept;

    // Audio-thread view (or while stopped).
    [[nodiscard]] double width_target() const noexcept { return width_ramp_.target(); }
    [[nodiscard]] double depth_target() const noexcept { return depth_target_; }
    [[nodiscard]] bool ramping() const noexcept
    {
        return width_ramp_.active() || depth_remaining_ != 0;
    }
    // True while the v1.1 side path runs (a non-default delay, reverse, mix
    // or LP, or a ramp of one of them).
    [[nodiscard]] bool extended() const noexcept { return extended_; }
    // Current side delay in frames (the tap being faded to, if fading).
    [[nodiscard]] std::uint32_t delay_frames() const noexcept { return delay_fading_ ? delay_b_ : delay_a_; }
    [[nodiscard]] bool lp_active() const noexcept { return lp_active_; }

    // Result of the most recent set_config() or prepare().
    [[nodiscard]]
    SurroundError last_error() const noexcept { return last_error_; }

    // Zeroes all all-pass states. Processing must be stopped.
    void reset() noexcept;

    // No fixed delay (all-pass phase is frequency dependent).
    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept { return 0; }

    // True when the prepared configuration is an exact bypass.
    [[nodiscard]]
    bool is_bypassed() const noexcept { return bypass_; }

    // True when the all-pass network is active (prepared depth > 0).
    [[nodiscard]]
    bool allpass_active() const noexcept { return allpass_active_; }

    // Prepared all-pass coefficients c_i.
    [[nodiscard]]
    const std::array<double, section_count>& coefficients() const noexcept
    {
        return coefficients_;
    }

    // Break (-90 degree) frequencies in Hz for the prepared depth.
    [[nodiscard]]
    const std::array<double, section_count>& break_frequencies() const noexcept
    {
        return break_hz_;
    }

    // Stage switch hooks (audio thread, see AudioProcessorChain).
    // rearm_rt(): clears the all-pass state.
    // settle_rt(): while switched off, completes the width and depth ramps.
    // warmup_frames(): frames until the start-up transient of the re-armed
    // all-pass network has decayed below 1e-5 (its slowest pole), at most
    // 100 ms; 0 without the all-pass.
    void rearm_rt() noexcept;
    void settle_rt() noexcept;
    [[nodiscard]] std::uint32_t warmup_frames() const noexcept;

private:
    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    template <bool Ramped>
    void run(const AudioBlock& block) noexcept;
    void finish_ramps() noexcept;

    // v1.1 side path.
    void run_extended(const AudioBlock& block) noexcept;
    void finish_extended() noexcept;
    void update_extended() noexcept;
    void clear_extended_state() noexcept;
    void set_lp_cutoff(double hz) noexcept;
    void start_delay_fade(std::uint32_t frames) noexcept;
    [[nodiscard]] std::uint32_t delay_frames_for(double ms) const noexcept;
    [[nodiscard]] double clamp_lp(double hz) const noexcept;

    ControlOwned<DifferentialSurroundConfig> config_;
    SurroundError last_error_{SurroundError::none};

    // Prepared parameters.
    double width_{1.0};
    bool bypass_{true};
    bool allpass_active_{false};
    std::array<double, section_count> coefficients_{};
    std::array<double, section_count> break_hz_{};

    // Audio-thread state: one all-pass state per section (side path only).
    std::array<double, section_count> state_{};

    // Live-update state (audio thread).
    ParamRamp width_ramp_;
    std::uint32_t width_ramp_frames_{1};
    std::uint32_t depth_ramp_frames_{1};
    double depth_target_{0.0};
    std::uint32_t depth_remaining_{0};
    std::array<double, section_count> coef_step_{};
    std::array<double, section_count> coef_target_{};

    // v1.1 side path state (allocated in prepare()).
    bool extended_{false};
    double rate_{48000.0};            // the rate being prepared / prepared
    std::uint32_t extra_ramp_frames_{1};
    std::uint32_t lp_ramp_frames_{1};
    std::vector<double> side_ring_;   // max delay + 1 frames
    std::uint32_t ring_pos_{0};
    std::uint32_t delay_a_{0};        // current tap
    std::uint32_t delay_b_{0};        // tap being faded to
    bool delay_fading_{false};
    std::int64_t delay_pending_{-1};  // queued tap while fading (-1 = none)
    ParamRamp delay_fade_;            // 0 -> 1
    ParamRamp reverse_ramp_;          // +1 / -1
    ParamRamp mix_ramp_;
    bool lp_active_{false};           // the filter runs (on, or fading out)
    ParamRamp lp_mix_ramp_;           // 0 = unfiltered, 1 = filtered
    ParamRamp lp_log_ramp_;           // ln(cutoff Hz)
    std::uint32_t lp_counter_{0};
    double lp_a1_{0.0};
    double lp_a2_{0.0};
    double lp_a3_{0.0};
    double lp_ic1_{0.0};
    double lp_ic2_{0.0};
};

} // namespace ciayn::dsp
