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

struct ReverbConfig {
    static constexpr double min_room_size = 0.5;
    static constexpr double max_room_size = 2.0;
    static constexpr double min_decay_seconds = 0.2;
    static constexpr double max_decay_seconds = 12.0;
    static constexpr double min_damping_hz = 500.0;
    static constexpr double max_damping_hz = 20000.0;
    static constexpr double min_pre_delay_ms = 0.0;
    static constexpr double max_pre_delay_ms = 100.0;
    static constexpr double min_level = 0.0;   // wet
    static constexpr double max_level = 1.0;
    static constexpr double min_dry = 0.0;     // 1.2: up to 2.0 (+6.02 dB)
    static constexpr double max_dry = 2.0;
    static constexpr double min_width = 0.0;
    static constexpr double max_width = 2.0;

    // Supported sample rates (bound delay memory, see StereoReverb).
    static constexpr std::uint32_t min_sample_rate = 8000;
    static constexpr std::uint32_t max_sample_rate = 192000;

    // The damping frequency must be below this fraction of the sample rate.
    static constexpr double max_damping_fraction = 0.45;

    // Scales early-reflection times and FDN delay lengths.
    double room_size{1.0};

    // Designed broadband (DC) decay time to -60 dB, in seconds.
    double decay_time_seconds{2.0};

    // Frequency at which the designed decay time is half of
    // decay_time_seconds.
    double damping_frequency_hz{6000.0};

    // Delay of the whole wet path (early reflections and late tail).
    double pre_delay_ms{15.0};

    // Output mix: y = dry * x + wet * reverb(x). Linear gains: wet 0-1,
    // dry 0-2 (2.0 = +6.02 dB of the unprocessed signal).
    double wet{0.25};
    double dry{1.0};

    // Side gain of the wet signal: 0 = mono wet, 1 = unchanged.
    double stereo_width{1.0};
};

enum class ReverbError {
    none,
    sample_rate_invalid,
    room_size_invalid,
    decay_invalid,
    damping_invalid,
    damping_above_limit,
    pre_delay_invalid,
    wet_invalid,
    dry_invalid,
    width_invalid,
    memory_limit_exceeded,
};

[[nodiscard]]
const char* to_string(ReverbError error) noexcept;

// Sample-rate-independent validation. Reports the first problem found.
[[nodiscard]]
ReverbError validate_config(const ReverbConfig& config) noexcept;

// Hybrid stereo algorithmic reverb (v1): pre-delay, 12-tap-per-channel
// early reflections and an 8-line feedback delay network (FDN).
//
// Late reverb (per frame, s = delay-line outputs):
//   q_i <- (1 - a_i) s_i + a_i q_i          one-pole damping
//   f    = H (g_i q_i)                       H = Hadamard_8 / sqrt(8)
//   w_i  = f_i + bL_i uL + bR_i uR           write into delay line i
//   late = (cL . s, cR . s)
// with g_i = 10^(-3 m_i / (fs T60)). The loop gain is bounded by
// max g_i < 1, so the network is stable for every valid configuration.
//
// Output: y = dry * x + wet * widthMS(ER + late). The dry path is not
// delayed (latency_samples() == 0); pre-delay applies to the wet path only.
//
// wet == 0 and dry == 1 is an exact bypass (buffers untouched).
//
// Threading: set_config(), prepare() and reset() run on a control thread
// while processing is stopped. There is no live parameter change in v1.
class StereoReverb final : public AudioProcessor {
public:
    static constexpr std::size_t line_count = 8;
    static constexpr std::size_t tap_count = 12;

    // Defensive bound on prepared delay memory (worst valid case ~0.86 MiB).
    static constexpr std::size_t max_memory_bytes = std::size_t{4} * 1024U * 1024U;

    // Values below this magnitude (~ -600 dB) are flushed to zero.
    static constexpr double flush_threshold = 1.0e-30;

    // FDN base delays in ms at room_size 1 (rounded to distinct primes).
    static constexpr std::array<double, line_count> base_delays_ms{
        29.7, 37.1, 41.1, 43.7, 47.9, 53.3, 59.9, 67.1};

    // Early-reflection tap times in ms at room_size 1.
    static constexpr std::array<double, tap_count> left_tap_ms{
        3.1, 7.3, 11.2, 14.9, 19.7, 23.3, 28.1, 32.9, 37.4, 42.6, 47.9, 52.7};
    static constexpr std::array<double, tap_count> right_tap_ms{
        4.3, 8.1, 12.6, 16.4, 20.8, 25.0, 29.6, 34.2, 39.1, 44.0, 49.4, 53.9};

    // Sum of squared early-reflection gains per output channel.
    static constexpr double er_energy = 0.5;

    explicit StereoReverb(ReverbConfig config = {}) noexcept;

    // Validates and stores a configuration, applied at the next prepare().
    // On error the stored configuration is unchanged.
    [[nodiscard]]
    ReverbError set_config(const ReverbConfig& config) noexcept;

    [[nodiscard]]
    const ReverbConfig& config() const noexcept { return config_.get(); }

    // Floats cleared per block while re-arming the reverb (bounded work).
    static constexpr std::size_t clear_chunk_floats = 16384;
    // Sub-block length of the decay/damping interpolation.
    static constexpr std::uint32_t decay_step_frames = 32;

    // ---- derivation helper (shared by prepare() and live updates) ----
    // Feedback gains g_i and damping coefficients a_i for the given FDN
    // delay lengths, decay time and damping frequency.
    static void feedback_for(const std::array<std::uint32_t, line_count>& lengths,
                             double decay_seconds, double damping_hz, std::uint32_t sample_rate,
                             std::array<double, line_count>& gains,
                             std::array<double, line_count>& damping) noexcept;

    // Real-time (audio thread, between blocks):
    //   reverb_mix: ramps wet, dry and width over 20 ms. If the wet level
    //     leaves 0 after the tail was frozen (dry-only mode), the FDN and
    //     the early-reflection ring are first cleared in chunks of at most
    //     clear_chunk_floats per block (wet held at 0, dry still ramps),
    //     then wet ramps up from 0. Reaching wet 0 enters dry-only mode
    //     after the ramp; dry-only plus dry 1 is the exact bypass.
    //   reverb_decay: feedback gains and damping coefficients are
    //     interpolated every decay_step_frames over 100 ms (all gains < 1
    //     throughout, so the FDN stays stable).
    void apply_live(const LiveUpdate& update) noexcept;

    // Audio-thread view (or while stopped).
    [[nodiscard]] double wet_target() const noexcept { return clearing_ ? pending_wet_ : wet_ramp_.target(); }
    [[nodiscard]] double dry_target() const noexcept { return dry_ramp_.target(); }
    [[nodiscard]] double width_target() const noexcept { return width_ramp_.target(); }
    [[nodiscard]] bool is_clearing() const noexcept { return clearing_; }
    [[nodiscard]] bool is_dry_only() const noexcept { return dry_only_; }
    [[nodiscard]] bool ramping() const noexcept
    {
        return wet_ramp_.active() || dry_ramp_.active() || width_ramp_.active()
            || decay_remaining_ != 0 || clearing_;
    }

    // Result of the most recent set_config() or prepare().
    [[nodiscard]]
    ReverbError last_error() const noexcept { return last_error_; }

    // Clears all delay lines and filter states. Processing must be stopped.
    void reset() noexcept;

    // The dry path is not delayed.
    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept { return 0; }

    // Pre-delay of the wet path, in frames.
    [[nodiscard]]
    std::uint32_t pre_delay_samples() const noexcept { return pre_delay_; }

    // True when the prepared configuration is an exact bypass.
    [[nodiscard]]
    bool is_bypassed() const noexcept { return bypass_; }

    // Bytes of prepared delay storage (FDN lines + pre-delay/ER buffer).
    [[nodiscard]]
    std::size_t memory_bytes() const noexcept;

    [[nodiscard]]
    const std::array<std::uint32_t, line_count>& delay_lengths() const noexcept
    {
        return delay_lengths_;
    }

    // g_i (without the 1/sqrt(8) Hadamard normalisation).
    [[nodiscard]]
    const std::array<double, line_count>& feedback_gains() const noexcept
    {
        return gains_;
    }

    // One-pole damping coefficients a_i in [0, 1).
    [[nodiscard]]
    const std::array<double, line_count>& damping_coefficients() const noexcept
    {
        return damping_;
    }

    [[nodiscard]]
    const std::array<std::uint32_t, tap_count>& left_tap_delays() const noexcept
    {
        return left_taps_;
    }

    [[nodiscard]]
    const std::array<std::uint32_t, tap_count>& right_tap_delays() const noexcept
    {
        return right_taps_;
    }

    // Early-reflection gains a_k (identical for both output channels).
    [[nodiscard]]
    const std::array<double, tap_count>& tap_gains() const noexcept
    {
        return tap_gains_;
    }

    // Stage switch hooks (audio thread, see AudioProcessorChain).
    // rearm_rt(): the tail frozen while switched off is never played: with
    // a wet signal, the wet path is muted and re-armed through the bounded
    // chunked clear (clear_chunk_floats per block), then faded in; the
    // input feeding the emptied reverb is faded in over the same 20 ms, so
    // every reflection starts smoothly (no onset clicks).
    // settle_rt(): while switched off, completes the mix and decay ramps.
    void rearm_rt() noexcept;
    void settle_rt() noexcept;

private:
    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    template <bool Ramped>
    void process_frames(float* left, float* right, std::uint32_t n) noexcept;
    template <bool Ramped>
    void process_dry(const AudioBlock& block) noexcept;
    void process_live(const AudioBlock& block) noexcept;
    void clear_step() noexcept;
    void update_modes() noexcept;
    void set_decay_coefficients(double t) noexcept;

    ControlOwned<ReverbConfig> config_;
    ReverbError last_error_{ReverbError::none};

    // Prepared parameters.
    bool bypass_{true};
    bool dry_only_{false};
    double wet_{0.0};
    double dry_{1.0};
    double width_{1.0};
    std::uint32_t pre_delay_{0};
    std::array<std::uint32_t, line_count> delay_lengths_{};
    std::array<std::size_t, line_count> line_offsets_{};
    std::array<double, line_count> gains_{};
    std::array<double, line_count> scaled_gains_{};   // g_i / sqrt(8)
    std::array<double, line_count> damping_{};
    std::array<std::uint32_t, tap_count> left_taps_{};
    std::array<std::uint32_t, tap_count> right_taps_{};
    std::array<double, tap_count> tap_gains_{};

    // Audio-thread state (allocated in prepare(), never resized in process()).
    std::vector<float> lines_;      // all FDN lines, contiguous
    std::vector<float> input_left_;  // pre-delay / early-reflection ring
    std::vector<float> input_right_;
    std::array<std::uint32_t, line_count> line_pos_{};
    std::array<double, line_count> lowpass_{};
    std::uint32_t input_pos_{0};

    // Live-update state (audio thread).
    ParamRamp wet_ramp_;
    ParamRamp dry_ramp_;
    ParamRamp width_ramp_;
    std::uint32_t mix_ramp_frames_{1};
    bool clearing_{false};
    bool feed_fade_pending_{false};   // stage re-arm: fade the input in after the clear
    ParamRamp feed_ramp_;             // input gain into the reverb (1 except after a re-arm)
    double pending_wet_{0.0};
    std::size_t clear_pos_{0};
    std::uint32_t decay_ramp_frames_{1};
    std::uint32_t decay_remaining_{0};
    std::array<double, line_count> gains_from_{};
    std::array<double, line_count> damping_from_{};
    std::array<double, line_count> gains_to_{};
    std::array<double, line_count> damping_to_{};
};

} // namespace ciayn::dsp
