// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/fir_design.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace ciayn::dsp {

namespace {

using Config = FirEqualizerConfig;

// Standard deviation, in octaves, of a Gaussian whose full width at half
// maximum is bandwidth_octaves.
double band_sigma(double bandwidth_octaves) noexcept
{
    return bandwidth_octaves / (2.0 * std::sqrt(2.0 * std::numbers::ln2));
}

// Modified Bessel function of the first kind, order 0 (power series).
double bessel_i0(double x) noexcept
{
    const double quarter_x2 = 0.25 * x * x;
    double sum = 1.0;
    double term = 1.0;

    for (int k = 1; k < 1000; ++k) {
        const auto kd = static_cast<double>(k);
        term *= quarter_x2 / (kd * kd);
        sum += term;

        if (term < sum * 1.0e-17)
            break;
    }

    return sum;
}

// Frequency-sampling grid size: power of two >= 4 * taps.
std::uint32_t grid_size(std::uint32_t taps) noexcept
{
    std::uint32_t k = 1;
    while (k < 4U * taps)
        k <<= 1U;
    return k;
}

bool is_flat(std::span<const EqBand> bands) noexcept
{
    return std::all_of(bands.begin(), bands.end(),
                       [](const EqBand& b) { return b.gain_db == 0.0; });
}

bool in_range(double value, double lo, double hi) noexcept
{
    return std::isfinite(value) && value >= lo && value <= hi;
}

} // namespace

const char* to_string(FirEqError error) noexcept
{
    switch (error) {
    case FirEqError::none:                    return "none";
    case FirEqError::sample_rate_invalid:     return "sample rate invalid";
    case FirEqError::tap_count_out_of_range:  return "tap count out of range";
    case FirEqError::tap_count_even:          return "tap count must be odd";
    case FirEqError::kaiser_beta_invalid:     return "Kaiser beta invalid";
    case FirEqError::too_many_bands:          return "too many bands";
    case FirEqError::frequency_invalid:       return "band frequency invalid";
    case FirEqError::frequency_above_nyquist: return "band frequency at or above Nyquist";
    case FirEqError::gain_invalid:            return "band gain invalid";
    case FirEqError::bandwidth_invalid:       return "band bandwidth invalid";
    case FirEqError::combined_gain_out_of_range:
        return "combined band gain out of range";
    }
    return "unknown";
}

FirEqError validate_config(const FirEqualizerConfig& config) noexcept
{
    if (config.tap_count < Config::min_tap_count
        || config.tap_count > Config::max_tap_count) {
        return FirEqError::tap_count_out_of_range;
    }

    if (config.tap_count % 2U == 0U)
        return FirEqError::tap_count_even;

    if (!in_range(config.kaiser_beta, 0.0, Config::max_kaiser_beta))
        return FirEqError::kaiser_beta_invalid;

    if (config.bands.size() > Config::max_bands)
        return FirEqError::too_many_bands;

    for (const EqBand& band : config.bands) {
        if (!std::isfinite(band.frequency_hz) || band.frequency_hz <= 0.0)
            return FirEqError::frequency_invalid;

        if (!in_range(band.gain_db, Config::min_gain_db, Config::max_gain_db))
            return FirEqError::gain_invalid;

        if (!in_range(band.bandwidth_octaves,
                      Config::min_bandwidth_octaves,
                      Config::max_bandwidth_octaves)) {
            return FirEqError::bandwidth_invalid;
        }
    }

    return FirEqError::none;
}

FirEqError validate_config(const FirEqualizerConfig& config,
                           std::uint32_t sample_rate) noexcept
{
    if (sample_rate == 0)
        return FirEqError::sample_rate_invalid;

    if (const FirEqError error = validate_config(config);
        error != FirEqError::none) {
        return error;
    }

    const double nyquist = 0.5 * static_cast<double>(sample_rate);

    for (const EqBand& band : config.bands) {
        if (band.frequency_hz >= nyquist)
            return FirEqError::frequency_above_nyquist;
    }

    // Overlapping bands add in dB. Check the combined requested response
    // at every band centre and on a dense log grid from 1 Hz to Nyquist
    // (the sum of bells can peak between centres).
    const auto combined_ok = [&config](double f) noexcept {
        return std::fabs(requested_response_db(config.bands, f))
            <= Config::max_combined_gain_db;
    };

    for (const EqBand& band : config.bands) {
        if (!combined_ok(band.frequency_hz))
            return FirEqError::combined_gain_out_of_range;
    }

    constexpr int grid_points = 2048;
    const double log_span = std::log(nyquist);   // from 1 Hz

    for (int i = 0; i <= grid_points; ++i) {
        const double t = static_cast<double>(i) / grid_points;
        if (!combined_ok(std::exp(t * log_span)))
            return FirEqError::combined_gain_out_of_range;
    }

    return FirEqError::none;
}

double requested_response_db(std::span<const EqBand> bands,
                             double frequency_hz) noexcept
{
    if (!(frequency_hz > 0.0))
        return 0.0;

    double db = 0.0;

    for (const EqBand& band : bands) {
        const double x = std::log2(frequency_hz / band.frequency_hz)
                       / band_sigma(band.bandwidth_octaves);
        db += band.gain_db * std::exp(-0.5 * x * x);
    }

    return db;
}

FirEqError design_fir_equalizer(const FirEqualizerConfig& config,
                                std::uint32_t sample_rate,
                                std::vector<float>& coefficients)
{
    if (const FirEqError error = validate_config(config, sample_rate);
        error != FirEqError::none) {
        return error;
    }

    const std::uint32_t taps = config.tap_count;
    const std::uint32_t centre = (taps - 1U) / 2U;   // M

    std::vector<float> h(taps, 0.0F);

    // A flat request is an exact unit impulse: bit-exact delayed passthrough.
    if (is_flat(config.bands)) {
        h[centre] = 1.0F;
        coefficients = std::move(h);
        return FirEqError::none;
    }

    // 1. Sample the requested magnitude on a dense grid of K points.
    const std::uint32_t grid = grid_size(taps);          // K
    const std::uint32_t half = grid / 2U;                // K/2
    const std::uint32_t mask = grid - 1U;
    const double fs = static_cast<double>(sample_rate);

    std::vector<double> magnitude(half + 1U);
    for (std::uint32_t k = 0; k <= half; ++k) {
        const double f = static_cast<double>(k) * fs / static_cast<double>(grid);
        magnitude[k] = std::pow(10.0, requested_response_db(config.bands, f) / 20.0);
    }

    std::vector<double> cosine(grid);
    for (std::uint32_t j = 0; j < grid; ++j) {
        cosine[j] = std::cos(2.0 * std::numbers::pi
                             * static_cast<double>(j)
                             / static_cast<double>(grid));
    }

    const double beta = config.kaiser_beta;
    const double i0_beta = bessel_i0(beta);

    // 2. Zero-phase impulse response by real, even inverse DFT, then
    // 3. Kaiser window, mirrored around the centre tap.
    for (std::uint32_t m = 0; m <= centre; ++m) {
        double sum = 0.0;
        std::uint32_t index = 0;   // (k * m) mod K

        for (std::uint32_t k = 1; k < half; ++k) {
            index = (index + m) & mask;
            sum += magnitude[k] * cosine[index];
        }

        const double nyquist_term =
            (m % 2U == 0U) ? magnitude[half] : -magnitude[half];

        const double h0 =
            (magnitude[0] + nyquist_term + 2.0 * sum)
            / static_cast<double>(grid);

        const double r = static_cast<double>(m) / static_cast<double>(centre);
        const double window =
            bessel_i0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0_beta;

        const auto value = static_cast<float>(h0 * window);
        h[centre + m] = value;
        h[centre - m] = value;
    }

    coefficients = std::move(h);
    return FirEqError::none;
}

double realised_response_db(std::span<const float> coefficients,
                            std::uint32_t sample_rate,
                            double frequency_hz) noexcept
{
    if (coefficients.empty() || sample_rate == 0)
        return -300.0;

    const std::size_t centre = (coefficients.size() - 1U) / 2U;
    const double omega = 2.0 * std::numbers::pi * frequency_hz
                       / static_cast<double>(sample_rate);

    double amplitude = static_cast<double>(coefficients[centre]);
    for (std::size_t m = 1; m <= centre; ++m) {
        amplitude += 2.0 * static_cast<double>(coefficients[centre + m])
                   * std::cos(omega * static_cast<double>(m));
    }

    return 20.0 * std::log10(std::max(std::fabs(amplitude), 1.0e-15));
}

ResponseReport measure_response(std::span<const EqBand> bands,
                                std::span<const float> coefficients,
                                std::uint32_t sample_rate,
                                std::size_t num_points,
                                double min_frequency_hz,
                                double max_fraction_of_nyquist)
{
    ResponseReport report;

    if (coefficients.empty() || sample_rate == 0)
        return report;

    num_points = std::max<std::size_t>(num_points, 2);

    const double f_max =
        max_fraction_of_nyquist * 0.5 * static_cast<double>(sample_rate);
    const double f_min =
        (min_frequency_hz > 0.0 && min_frequency_hz < f_max)
            ? min_frequency_hz
            : f_max * 0.01;

    const double log_ratio = std::log(f_max / f_min);
    report.points.reserve(num_points);

    for (std::size_t i = 0; i < num_points; ++i) {
        const double t = static_cast<double>(i)
                       / static_cast<double>(num_points - 1U);
        const double f = f_min * std::exp(t * log_ratio);

        ResponsePoint point;
        point.frequency_hz = f;
        point.requested_db = requested_response_db(bands, f);
        point.realised_db = realised_response_db(coefficients, sample_rate, f);
        point.deviation_db = point.realised_db - point.requested_db;

        if (std::fabs(point.deviation_db) > report.max_abs_deviation_db) {
            report.max_abs_deviation_db = std::fabs(point.deviation_db);
            report.worst_frequency_hz = f;
        }

        report.points.push_back(point);
    }

    return report;
}

} // namespace ciayn::dsp
