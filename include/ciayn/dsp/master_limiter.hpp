// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/param_ramp.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ciayn::dsp {

struct MasterLimiterConfig {
    static constexpr double min_ceiling_db = -12.0;
    static constexpr double max_ceiling_db = 0.0;
    static constexpr double min_lookahead_ms = 0.0;
    static constexpr double max_lookahead_ms = 20.0;
    static constexpr double min_release_ms = 1.0;
    static constexpr double max_release_ms = 2000.0;
    static constexpr double min_output_gain_db = -12.0;
    static constexpr double max_output_gain_db = 12.0;
    static constexpr double min_output_pan = -1.0;
    static constexpr double max_output_pan = 1.0;

    // Highest supported sample rate (bounds lookahead memory).
    static constexpr std::uint32_t max_sample_rate = 768000;

    // Sample-peak ceiling in dBFS (not true peak).
    double ceiling_db{-1.0};

    // Lookahead (= added latency) in milliseconds. 0 is allowed.
    double lookahead_ms{5.0};

    // Release time constant tau in milliseconds: the gain deficit decays
    // as exp(-t / tau).
    double release_ms{100.0};

    // v1.1: output gain (dB) and balance, applied before the peak detector,
    // so the ceiling also bounds them. Balance p attenuates the opposite
    // side: p <= 0: left x1, right x(1 + p); p >= 0: left x(1 - p), right x1.
    double output_gain_db{0.0};
    double output_pan{0.0};
};

enum class LimiterError {
    none,
    sample_rate_invalid,
    ceiling_invalid,
    lookahead_invalid,
    release_invalid,
    output_gain_invalid,
    output_pan_invalid,
};

[[nodiscard]]
const char* to_string(LimiterError error) noexcept;

// Sample-rate-independent validation. Reports the first problem found.
[[nodiscard]]
LimiterError validate_config(const MasterLimiterConfig& config) noexcept;

// Stereo-linked lookahead sample-peak limiter (v1).
//
// Per stereo frame n (c = linear ceiling, L = lookahead frames,
// g = gain, initially 1):
//   1. Sanitise: non-finite samples become 0. v1.1: scale by the output
//      factors (gain x balance; skipped when both are exactly 1, the v1
//      path). p[n] = max(|left[n]|, |right[n]|).
//   2. P = max of p over the inclusive window [n-L, n]
//      (monotonic deque of (peak, frame index)).
//   3. req = (P > c) ? c / P : 1.
//   4. If req < g: g = req (immediate attack).
//      Else: g = min(1 - (1 - g) * alpha, req) (exponential release,
//      capped at the safe gain).
//   5. Output the frame delayed by L samples, both channels times g.
//
// The output frame n-L is always inside the window, so for finite input
// |output| <= c * (1 + 1e-6) (float rounding tolerance). This is a
// sample-peak guarantee only; inter-sample (true) peaks may exceed c.
//
// Threading
// ---------
// set_config(), config(), prepare() and reset() belong to the control
// thread (set_config() may run during processing; it takes effect at the
// next prepare()). apply_live() runs on the audio thread between blocks:
// limiter_ceiling ramps the linear ceiling over 50 ms (the sample-peak
// guarantee holds for the instantaneous ceiling), limiter_release sets the
// release coefficient. gain() reads audio-thread state: call it only
// from the audio thread or while processing is stopped. metered_gain()
// is safe from any thread (lock-free atomic published once per block).
class MasterLimiter final : public AudioProcessor {
public:
    static_assert(std::atomic<float>::is_always_lock_free,
                  "MasterLimiter metering requires lock-free std::atomic<float>");

    explicit MasterLimiter(MasterLimiterConfig config = {}) noexcept;

    // Validates and stores a configuration, applied at the next prepare().
    // On error the stored configuration is unchanged.
    [[nodiscard]]
    LimiterError set_config(const MasterLimiterConfig& config) noexcept;

    [[nodiscard]]
    const MasterLimiterConfig& config() const noexcept { return config_.get(); }

    // ---- derivation helpers (shared by prepare() and live updates) ----
    [[nodiscard]] static double ceiling_linear_for(double ceiling_db) noexcept;
    [[nodiscard]] static double release_alpha_for(double release_ms, std::uint32_t sample_rate) noexcept;
    // Output factors for gain (dB) and balance: left = G * bL, right = G * bR.
    static void output_factors_for(double gain_db, double pan, double& left, double& right) noexcept;

    // Real-time: applies limiter_ceiling / limiter_release /
    // limiter_output (factors ramped over 20 ms). Other targets are ignored.
    void apply_live(const LiveUpdate& update) noexcept;

    // Audio-thread view (or while stopped): ramp target and whether a
    // ceiling ramp is in progress.
    [[nodiscard]] double ceiling_target() const noexcept { return ceiling_ramp_.target(); }
    [[nodiscard]] bool ceiling_ramping() const noexcept { return ceiling_ramp_.active(); }
    [[nodiscard]] double output_left_target() const noexcept { return out_left_ramp_.target(); }
    [[nodiscard]] double output_right_target() const noexcept { return out_right_ramp_.target(); }
    // True while the input is scaled (factors not both exactly 1, or ramping).
    [[nodiscard]] bool output_scaled() const noexcept { return scaled_; }

    // Result of the most recent set_config() or prepare().
    [[nodiscard]]
    LimiterError last_error() const noexcept { return last_error_; }

    // Clears delay line, peak window and gain state without allocating.
    // Processing must be stopped.
    void reset() noexcept;

    // Lookahead delay in frames; 0 when unprepared.
    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept;

    // Current linear gain. Audio thread only (or while stopped).
    [[nodiscard]]
    double gain() const noexcept { return gain_; }

    // Linear gain at the end of the most recent block. Any thread.
    [[nodiscard]]
    float metered_gain() const noexcept
    {
        return metered_gain_.load(std::memory_order_relaxed);
    }

    // Prepared derived values (for documentation/tests).
    [[nodiscard]]
    double ceiling_linear() const noexcept { return ceiling_; }

    [[nodiscard]]
    double release_coefficient() const noexcept { return alpha_; }

    // Stage switch hooks (audio thread, see AudioProcessorChain).
    // rearm_rt(): forgets the detector window and the gain (the delay line
    // is flushed by the warm-up of warmup_frames() = lookahead frames).
    // settle_rt(): while switched off, completes the ceiling and output ramps.
    void rearm_rt() noexcept;
    void settle_rt() noexcept;
    [[nodiscard]] std::uint32_t warmup_frames() const noexcept { return lookahead_; }

private:
    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    template <bool Scaled>
    void run(const AudioBlock& block) noexcept;
    void update_scaled() noexcept;

    // Monotonic (strictly decreasing) deque in preallocated ring arrays.
    void window_push(float peak) noexcept;

    ControlOwned<MasterLimiterConfig> config_;
    LimiterError last_error_{LimiterError::none};

    // Prepared parameters.
    double ceiling_{1.0};
    double alpha_{0.0};
    std::uint32_t lookahead_{0};
    std::uint32_t ceiling_ramp_frames_{1};
    ParamRamp ceiling_ramp_;
    ParamRamp out_left_ramp_;
    ParamRamp out_right_ramp_;
    std::uint32_t output_ramp_frames_{1};
    bool scaled_{false};

    // Audio-thread state (allocated in prepare()).
    std::vector<float> delay_left_;
    std::vector<float> delay_right_;
    std::uint32_t delay_pos_{0};

    std::vector<float> window_peak_;
    std::vector<std::uint64_t> window_index_;
    std::uint32_t window_head_{0};
    std::uint32_t window_size_{0};

    std::uint64_t frame_{0};
    double gain_{1.0};

    // Published once per block for any-thread metering.
    std::atomic<float> metered_gain_{1.0F};
};

} // namespace ciayn::dsp
