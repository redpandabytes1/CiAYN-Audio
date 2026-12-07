// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ciayn::dsp {

// One equalizer band: a bell-shaped boost or cut on a log-frequency axis.
struct EqBand {
    // Centre frequency in Hz. Must be > 0 and below Nyquist.
    double frequency_hz{1000.0};

    // Gain at the centre frequency in dB. Positive boosts, negative cuts.
    double gain_db{0.0};

    // Full width, in octaves, at which the band's dB gain has fallen to
    // half its centre value.
    double bandwidth_octaves{1.0};
};

struct FirEqualizerConfig {
    // Odd tap counts only (Type I linear phase).
    // 1023 is the default; 2047, 4095 and 8191 trade latency and CPU for
    // better low-frequency resolution.
    static constexpr std::uint32_t default_tap_count = 1023;
    static constexpr std::uint32_t min_tap_count = 15;
    static constexpr std::uint32_t max_tap_count = 8191;

    static constexpr double default_kaiser_beta = 6.0;
    static constexpr double max_kaiser_beta = 20.0;

    static constexpr double min_gain_db = -24.0;
    static constexpr double max_gain_db = 24.0;

    // Limit on the combined (summed) requested response of overlapping
    // bands, checked between 1 Hz and Nyquist.
    static constexpr double max_combined_gain_db = 30.0;

    static constexpr double min_bandwidth_octaves = 0.05;
    static constexpr double max_bandwidth_octaves = 6.0;

    static constexpr std::size_t max_bands = 32;

    std::uint32_t tap_count{default_tap_count};
    double kaiser_beta{default_kaiser_beta};
    std::vector<EqBand> bands;
};

enum class FirEqError {
    none,
    sample_rate_invalid,
    tap_count_out_of_range,
    tap_count_even,
    kaiser_beta_invalid,
    too_many_bands,
    frequency_invalid,
    frequency_above_nyquist,
    gain_invalid,
    bandwidth_invalid,
    combined_gain_out_of_range,
};

[[nodiscard]]
const char* to_string(FirEqError error) noexcept;

// Sample-rate-independent validation. Reports the first problem found.
[[nodiscard]]
FirEqError validate_config(const FirEqualizerConfig& config) noexcept;

// Full validation, including Nyquist constraints for sample_rate and the
// combined-gain limit of overlapping bands.
[[nodiscard]]
FirEqError validate_config(const FirEqualizerConfig& config,
                           std::uint32_t sample_rate) noexcept;

// The requested (ideal) response in dB at frequency_hz: the sum of each
// band's Gaussian-on-log-frequency bell. 0 dB at and below 0 Hz.
[[nodiscard]]
double requested_response_db(std::span<const EqBand> bands,
                             double frequency_hz) noexcept;

// Designs symmetric Type I linear-phase FIR coefficients by windowed
// frequency sampling (see docs/architecture/dsp-core.md).
// Non-real-time: allocates and may take milliseconds to ~1 s at 8191 taps.
// On success replaces coefficients; on error leaves it unchanged.
[[nodiscard]]
FirEqError design_fir_equalizer(const FirEqualizerConfig& config,
                                std::uint32_t sample_rate,
                                std::vector<float>& coefficients);

// The response actually realised by coefficients at frequency_hz, in dB,
// evaluated from the zero-phase amplitude
//   A(w) = h[M] + 2 * sum_{m=1..M} h[M+m] cos(w m).
// coefficients must be symmetric with an odd length.
[[nodiscard]]
double realised_response_db(std::span<const float> coefficients,
                            std::uint32_t sample_rate,
                            double frequency_hz) noexcept;

struct ResponsePoint {
    double frequency_hz{0.0};
    double requested_db{0.0};
    double realised_db{0.0};
    double deviation_db{0.0};   // realised - requested
};

struct ResponseReport {
    std::vector<ResponsePoint> points;
    double max_abs_deviation_db{0.0};
    double worst_frequency_hz{0.0};
};

// Compares requested and realised responses at num_points log-spaced
// frequencies from min_frequency_hz to max_fraction_of_nyquist * fs/2.
[[nodiscard]]
ResponseReport measure_response(std::span<const EqBand> bands,
                                std::span<const float> coefficients,
                                std::uint32_t sample_rate,
                                std::size_t num_points = 512,
                                double min_frequency_hz = 20.0,
                                double max_fraction_of_nyquist = 0.95);

} // namespace ciayn::dsp
