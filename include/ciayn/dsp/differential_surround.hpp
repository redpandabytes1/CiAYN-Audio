#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace ciayn::dsp {

struct DifferentialSurroundConfig {
    static constexpr double min_width = 0.0;
    static constexpr double max_width = 2.0;
    static constexpr double min_depth = 0.0;
    static constexpr double max_depth = 1.0;

    // Side gain: 0 = mono, 1 = unchanged, 2 = double the side component.
    double width{1.0};

    // All-pass phase dispersion of the side component: 0 = none (exact
    // bypass of the all-pass network), 1 = maximum.
    double depth{0.0};
};

enum class SurroundError {
    none,
    sample_rate_invalid,
    width_invalid,
    depth_invalid,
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
// At the default configuration (width 1, depth 0) process() is an exact
// bypass and does not touch the buffers.
//
// Threading: set_config(), prepare() and reset() run on a control thread
// while processing is stopped. There is no live parameter change in v1.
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

    explicit DifferentialSurround(DifferentialSurroundConfig config = {}) noexcept;

    // Validates and stores a configuration, applied at the next prepare().
    // On error the stored configuration is unchanged.
    [[nodiscard]]
    SurroundError set_config(const DifferentialSurroundConfig& config) noexcept;

    [[nodiscard]]
    const DifferentialSurroundConfig& config() const noexcept { return config_; }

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

private:
    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    DifferentialSurroundConfig config_;
    SurroundError last_error_{SurroundError::none};

    // Prepared parameters.
    double width_{1.0};
    bool bypass_{true};
    bool allpass_active_{false};
    std::array<double, section_count> coefficients_{};
    std::array<double, section_count> break_hz_{};

    // Audio-thread state: one all-pass state per section (side path only).
    std::array<double, section_count> state_{};
};

} // namespace ciayn::dsp
