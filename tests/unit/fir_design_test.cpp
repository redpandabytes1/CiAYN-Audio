// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/fir_design.hpp>

#include "test_check.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <vector>

namespace {

using ciayn::dsp::EqBand;
using ciayn::dsp::FirEqError;
using ciayn::dsp::FirEqualizerConfig;
using ciayn::test::check;

namespace dsp = ciayn::dsp;

constexpr std::uint32_t kRate = 48000;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

FirEqualizerConfig make_config(std::vector<EqBand> bands,
                               std::uint32_t taps = FirEqualizerConfig::default_tap_count)
{
    FirEqualizerConfig config;
    config.tap_count = taps;
    config.bands = std::move(bands);
    return config;
}

std::vector<float> design(const FirEqualizerConfig& config,
                          std::uint32_t rate = kRate)
{
    std::vector<float> h;
    if (dsp::design_fir_equalizer(config, rate, h) != FirEqError::none)
        h.clear();
    return h;
}

bool symmetric(const std::vector<float>& h)
{
    for (std::size_t n = 0; n < h.size(); ++n) {
        if (h[n] != h[h.size() - 1U - n])
            return false;
    }
    return !h.empty();
}

bool all_finite(const std::vector<float>& h)
{
    for (const float v : h) {
        if (!std::isfinite(v))
            return false;
    }
    return true;
}

double realised(const std::vector<float>& h, double f)
{
    return dsp::realised_response_db(h, kRate, f);
}

void print_point(const char* label, const FirEqualizerConfig& config,
                 const std::vector<float>& h, double f)
{
    const double req = dsp::requested_response_db(config.bands, f);
    const double real = realised(h, f);
    std::printf("[INFO] %-34s f=%8.1f Hz  requested=%8.3f dB  "
                "realised=%8.3f dB  deviation=%7.3f dB\n",
                label, f, req, real, real - req);
}

// ------------------------------------------------------------------
// Validation
// ------------------------------------------------------------------

FirEqError check_band(EqBand band, std::uint32_t rate = kRate)
{
    return dsp::validate_config(make_config({band}), rate);
}

void test_validation()
{
    check(dsp::validate_config(FirEqualizerConfig{}, kRate) == FirEqError::none
              && FirEqualizerConfig{}.tap_count == 1023,
          "Default config valid, default taps 1023");

    bool options_ok = true;
    for (const std::uint32_t taps : {15U, 1023U, 2047U, 4095U, 8191U})
        options_ok = options_ok
            && dsp::validate_config(make_config({}, taps)) == FirEqError::none;
    check(options_ok, "Tap options 15/1023/2047/4095/8191 accepted");

    check(dsp::validate_config(make_config({}, 1024)) == FirEqError::tap_count_even
              && dsp::validate_config(make_config({}, 2048)) == FirEqError::tap_count_even,
          "Even tap counts rejected");

    check(dsp::validate_config(make_config({}, 13)) == FirEqError::tap_count_out_of_range
              && dsp::validate_config(make_config({}, 0)) == FirEqError::tap_count_out_of_range
              && dsp::validate_config(make_config({}, 8193)) == FirEqError::tap_count_out_of_range,
          "Tap counts outside 15..8191 rejected");

    bool beta_ok = true;
    for (const double beta : {-0.1, 20.1, kNaN, kInf}) {
        FirEqualizerConfig config;
        config.kaiser_beta = beta;
        beta_ok = beta_ok
            && dsp::validate_config(config) == FirEqError::kaiser_beta_invalid;
    }
    check(beta_ok, "Invalid Kaiser beta rejected");

    check(dsp::validate_config(make_config(std::vector<EqBand>(33, EqBand{})))
              == FirEqError::too_many_bands
              && dsp::validate_config(make_config(std::vector<EqBand>(32, EqBand{})))
              == FirEqError::none,
          "More than 32 bands rejected, 32 accepted");

    bool freq_ok = true;
    for (const double f : {0.0, -100.0, kNaN, kInf, -kInf})
        freq_ok = freq_ok && check_band({f, 3.0, 1.0}) == FirEqError::frequency_invalid;
    check(freq_ok, "Zero, negative and non-finite frequencies rejected");

    check(check_band({24000.0, 3.0, 1.0}) == FirEqError::frequency_above_nyquist
              && check_band({30000.0, 3.0, 1.0}) == FirEqError::frequency_above_nyquist
              && check_band({23999.0, 3.0, 1.0}) == FirEqError::none,
          "Frequency at/above Nyquist rejected, just below accepted");

    check(check_band({20000.0, 3.0, 1.0}, 48000) == FirEqError::none
              && check_band({20000.0, 3.0, 1.0}, 32000)
                     == FirEqError::frequency_above_nyquist,
          "Nyquist check depends on sample rate");

    check(dsp::validate_config(FirEqualizerConfig{}, 0)
              == FirEqError::sample_rate_invalid,
          "Zero sample rate rejected");

    bool gain_ok = true;
    for (const double g : {24.01, -24.01, 100.0, kNaN, kInf, -kInf})
        gain_ok = gain_ok && check_band({1000.0, g, 1.0}) == FirEqError::gain_invalid;
    check(gain_ok
              && check_band({1000.0, 24.0, 1.0}) == FirEqError::none
              && check_band({1000.0, -24.0, 1.0}) == FirEqError::none,
          "Gains outside +/-24 dB or non-finite rejected, limits accepted");

    bool bw_ok = true;
    for (const double bw : {0.0, -1.0, 0.049, 6.01, kNaN, kInf})
        bw_ok = bw_ok && check_band({1000.0, 3.0, bw}) == FirEqError::bandwidth_invalid;
    check(bw_ok
              && check_band({1000.0, 3.0, 0.05}) == FirEqError::none
              && check_band({1000.0, 3.0, 6.0}) == FirEqError::none,
          "Bandwidths outside 0.05..6 octaves rejected, limits accepted");

    check(dsp::validate_config(make_config({{1000.0, 20.0, 1.0},
                                            {1000.0, 20.0, 1.0}}), kRate)
              == FirEqError::combined_gain_out_of_range
              && dsp::validate_config(make_config({{1000.0, -20.0, 1.0},
                                                   {1100.0, -20.0, 1.0}}), kRate)
              == FirEqError::combined_gain_out_of_range,
          "Overlapping bands exceeding +/-30 dB combined rejected");

    check(dsp::validate_config(make_config({{1000.0, 15.0, 1.0},
                                            {1000.0, 15.0, 1.0}}), kRate)
              == FirEqError::none,
          "Overlapping bands within combined limit accepted");

    bool names_ok = true;
    for (int e = 0; e <= static_cast<int>(FirEqError::combined_gain_out_of_range); ++e) {
        const char* name = dsp::to_string(static_cast<FirEqError>(e));
        names_ok = names_ok && name != nullptr && std::strcmp(name, "unknown") != 0;
    }
    check(names_ok, "Every error has a description");

    std::vector<float> h{1.0F, 2.0F, 1.0F};
    check(dsp::design_fir_equalizer(make_config({}, 14), kRate, h)
              == FirEqError::tap_count_out_of_range
              && h.size() == 3,
          "Failed design leaves output coefficients unchanged");
}

// ------------------------------------------------------------------
// Requested response model
// ------------------------------------------------------------------

void test_requested_response()
{
    const std::vector<EqBand> bands{{1000.0, 6.0, 1.0}};

    check(std::fabs(dsp::requested_response_db(bands, 1000.0) - 6.0) < 1e-12,
          "Requested response equals band gain at centre");

    check(std::fabs(dsp::requested_response_db(bands, 1000.0 * std::sqrt(2.0)) - 3.0) < 1e-9
              && std::fabs(dsp::requested_response_db(bands, 1000.0 / std::sqrt(2.0)) - 3.0) < 1e-9,
          "Half gain at +/- half bandwidth (FWHM definition)");

    check(dsp::requested_response_db(bands, 0.0) == 0.0
              && dsp::requested_response_db(bands, -5.0) == 0.0,
          "Requested response is 0 dB at DC");

    const std::vector<EqBand> two{{1000.0, 6.0, 1.0}, {1000.0, -2.0, 1.0}};
    check(std::fabs(dsp::requested_response_db(two, 1000.0) - 4.0) < 1e-12,
          "Bands combine additively in dB");
}

// ------------------------------------------------------------------
// Coefficient design
// ------------------------------------------------------------------

void test_flat_design()
{
    for (const std::uint32_t taps : {15U, 1023U, 8191U}) {
        const auto h = design(make_config({{1000.0, 0.0, 1.0}}, taps));
        const std::uint32_t centre = (taps - 1U) / 2U;

        bool delta = h.size() == taps;
        for (std::uint32_t n = 0; delta && n < taps; ++n)
            delta = h[n] == (n == centre ? 1.0F : 0.0F);

        check(delta, taps == 15U   ? "Flat design is exact unit impulse (15 taps)"
                   : taps == 1023U ? "Flat design is exact unit impulse (1023 taps)"
                                   : "Flat design is exact unit impulse (8191 taps)");
    }

    const auto empty = design(make_config({}));
    check(empty.size() == 1023 && empty[511] == 1.0F,
          "Design with no bands is unit impulse");

    // Near-flat request exercises the full design path.
    const auto near_flat = design(make_config({{1000.0, 0.001, 1.0}}));
    const auto report = dsp::measure_response(
        std::vector<EqBand>{{1000.0, 0.001, 1.0}}, near_flat, kRate);
    check(report.max_abs_deviation_db < 1e-4,
          "Near-flat design is unity within 1e-4 dB");
}

void test_symmetry()
{
    const std::vector<std::vector<EqBand>> configs{
        {{1000.0, 6.0, 1.0}},
        {{4000.0, -9.0, 2.0}},
        {{60.0, 12.0, 0.3}},
        {{200.0, 4.0, 1.5}, {3000.0, -6.0, 1.0}, {10000.0, 5.0, 2.0}},
    };

    bool ok = true;
    for (const auto& bands : configs) {
        for (const std::uint32_t taps : {15U, 1023U, 2047U}) {
            const auto h = design(make_config(bands, taps));
            ok = ok && h.size() == taps && symmetric(h) && all_finite(h);
        }
    }

    check(ok, "Coefficients exactly symmetric and finite (12 designs)");
}

void test_positive_gain()
{
    const auto config = make_config({{1000.0, 6.0, 1.0}});
    const auto h = design(config);

    print_point("+6 dB @1 kHz, 1 oct, 1023 taps", config, h, 1000.0);
    print_point("+6 dB @1 kHz, 1 oct, 1023 taps", config, h, 1414.2);

    check(std::fabs(realised(h, 1000.0) - 6.0) < 0.1,
          "Positive band: centre within 0.1 dB of +6 dB");

    check(std::fabs(realised(h, 1000.0 * std::sqrt(2.0)) - 3.0) < 0.1
              && std::fabs(realised(h, 1000.0 / std::sqrt(2.0)) - 3.0) < 0.1,
          "Positive band: half-gain points within 0.1 dB");

    check(std::fabs(realised(h, 100.0)) < 0.05
              && std::fabs(realised(h, 10000.0)) < 0.05,
          "Positive band: far off-band within 0.05 dB of 0 dB");

    const auto report = dsp::measure_response(config.bands, h, kRate);
    std::printf("[INFO] +6 dB band: max |deviation| %.4f dB at %.1f Hz "
                "(%zu points, 20 Hz .. 0.95 Nyquist)\n",
                report.max_abs_deviation_db, report.worst_frequency_hz,
                report.points.size());
    check(report.points.size() == 512 && report.max_abs_deviation_db < 0.1,
          "Well-resolved band: max deviation over audio range < 0.1 dB");
}

void test_negative_gain()
{
    const auto config = make_config({{4000.0, -9.0, 2.0}});
    const auto h = design(config);

    print_point("-9 dB @4 kHz, 2 oct, 1023 taps", config, h, 4000.0);

    check(std::fabs(realised(h, 4000.0) + 9.0) < 0.05,
          "Negative band: centre within 0.05 dB of -9 dB");

    check(std::fabs(realised(h, 2000.0) + 4.5) < 0.05
              && std::fabs(realised(h, 8000.0) + 4.5) < 0.05,
          "Negative band: half-gain points within 0.05 dB");

    const auto report = dsp::measure_response(config.bands, h, kRate);
    check(report.max_abs_deviation_db < 0.05,
          "Negative band: max deviation over audio range < 0.05 dB");
}

void test_multi_band()
{
    const auto config = make_config(
        {{200.0, 4.0, 1.5}, {3000.0, -6.0, 1.0}, {10000.0, 5.0, 2.0}});
    const auto h = design(config);
    const auto report = dsp::measure_response(config.bands, h, kRate);

    std::printf("[INFO] 3-band (200 Hz/3 kHz/10 kHz), 1023 taps: max |deviation| "
                "%.3f dB at %.1f Hz\n",
                report.max_abs_deviation_db, report.worst_frequency_hz);

    check(std::fabs(realised(h, 3000.0) - dsp::requested_response_db(config.bands, 3000.0)) < 0.05
              && std::fabs(realised(h, 10000.0) - dsp::requested_response_db(config.bands, 10000.0)) < 0.05,
          "Multi-band: mid/high bands within 0.05 dB");

    // 200 Hz / 1.5 oct is near the 1023-tap resolution limit (~47 Hz bins,
    // widened by the window), so it is realised less accurately.
    check(report.max_abs_deviation_db < 0.6,
          "Multi-band: max deviation reported and below 0.6 dB");
}

// Deliberately difficult: a narrow low-frequency band whose width
// (~13 Hz FWHM) is far below the frequency resolution of short filters.
// The report must expose the shortfall; longer filters must improve it.
void test_narrow_low_frequency_band()
{
    const std::vector<EqBand> bands{{60.0, 12.0, 0.3}};

    double previous_error = kInf;
    bool improves = true;
    double error_1023 = 0.0;
    double error_8191 = 0.0;

    for (const std::uint32_t taps : {1023U, 2047U, 4095U, 8191U}) {
        const auto config = make_config(bands, taps);
        const auto h = design(config);
        const auto report = dsp::measure_response(bands, h, kRate);
        const double centre_error = std::fabs(realised(h, 60.0) - 12.0);

        std::printf("[INFO] Narrow 60 Hz +12 dB 0.3 oct, %4u taps: realised %.2f dB "
                    "at 60 Hz, max |deviation| %.2f dB at %.1f Hz\n",
                    taps, realised(h, 60.0), report.max_abs_deviation_db,
                    report.worst_frequency_hz);

        improves = improves && report.max_abs_deviation_db < previous_error;
        previous_error = report.max_abs_deviation_db;

        if (taps == 1023U)
            error_1023 = centre_error;
        if (taps == 8191U)
            error_8191 = centre_error;
    }

    check(error_1023 > 6.0,
          "Narrow band at 1023 taps is NOT realised (shortfall > 6 dB reported)");
    check(improves,
          "Longer filters monotonically reduce the reported deviation");
    check(error_8191 < 3.0,
          "Narrow band at 8191 taps within 3 dB, still not exact");
}

void test_extreme_configuration()
{
    // Six +24 dB bands spaced two octaves apart, plus a -24 dB band.
    const auto config = make_config({{40.0, 24.0, 0.5},
                                     {160.0, 24.0, 0.5},
                                     {640.0, -24.0, 0.5},
                                     {2560.0, 24.0, 0.5},
                                     {10240.0, 24.0, 0.5},
                                     {20000.0, 24.0, 0.5}});

    check(dsp::validate_config(config, kRate) == FirEqError::none,
          "Extreme +/-24 dB configuration valid");

    bool ok = true;
    for (const std::uint32_t taps : {15U, 1023U, 8191U}) {
        const auto h = design(make_config(config.bands, taps));
        ok = ok && all_finite(h) && symmetric(h);

        for (const auto& point : dsp::measure_response(config.bands, h, kRate).points)
            ok = ok && std::isfinite(point.realised_db);
    }

    check(ok, "Extreme designs finite, symmetric, finite responses");
}

// Frequency resolution depends on the filter's duration (taps / fs), not
// on the tap count alone: at a fixed tap count, higher sample rates
// resolve low frequencies less accurately.
void test_other_sample_rates()
{
    const std::vector<EqBand> bands{{1000.0, 6.0, 1.0}};

    const auto centre_error = [&bands](std::uint32_t rate, std::uint32_t taps) {
        const auto h = design(make_config(bands, taps), rate);
        const double error = h.empty()
            ? 99.0
            : std::fabs(dsp::realised_response_db(h, rate, 1000.0) - 6.0);
        std::printf("[INFO] +6 dB @1 kHz at %6u Hz, %4u taps: centre error %.3f dB\n",
                    rate, taps, error);
        return error;
    };

    const double e44 = centre_error(44100, 1023);
    const double e96 = centre_error(96000, 1023);
    const double e192 = centre_error(192000, 1023);
    const double e192_long = centre_error(192000, 2047);

    check(e44 < 0.1, "44.1 kHz, 1023 taps: 1 kHz band within 0.1 dB");
    check(e96 < e192 && e192 > 0.3,
          "At fixed taps, accuracy degrades with sample rate (reported, not hidden)");
    check(std::fabs(e192_long - e96) < 0.01,
          "192 kHz/2047 taps matches 96 kHz/1023 taps (same duration)");
}

} // namespace

int main()
{
    test_validation();
    test_requested_response();
    test_flat_design();
    test_symmetry();
    test_positive_gain();
    test_negative_gain();
    test_multi_band();
    test_narrow_low_frequency_band();
    test_extreme_configuration();
    test_other_sample_rates();

    return ciayn::test::finish("CiAYN FIR design");
}
