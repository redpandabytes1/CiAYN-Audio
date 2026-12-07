// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/fir_design.hpp>
#include <ciayn/dsp/fir_equalizer.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <numbers>
#include <span>
#include <vector>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::AudioProcessor;
using ciayn::dsp::EqBand;
using ciayn::dsp::FirEqError;
using ciayn::dsp::FirEqualizer;
using ciayn::dsp::FirEqualizerConfig;
using ciayn::test::check;

namespace dsp = ciayn::dsp;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 256;

using Signal = std::vector<float>;

FirEqualizerConfig make_config(std::vector<EqBand> bands,
                               std::uint32_t taps = FirEqualizerConfig::default_tap_count)
{
    FirEqualizerConfig config;
    config.tap_count = taps;
    config.bands = std::move(bands);
    return config;
}

// Deterministic white noise in [-amplitude, amplitude].
Signal noise(std::size_t length, std::uint32_t seed, float amplitude = 1.0F)
{
    Signal s(length);
    std::uint32_t state = seed;
    for (float& v : s) {
        state = state * 1664525U + 1013904223U;
        const auto unit = static_cast<float>(state >> 8) / 16777215.0F;
        v = amplitude * (2.0F * unit - 1.0F);
    }
    return s;
}

// Processes left/right in place through the AudioProcessor interface,
// splitting into blocks of the given sizes (cycled). Caller-side
// validation with accepts() before every block.
bool run(AudioProcessor& processor, Signal& left, Signal& right,
         std::initializer_list<std::uint32_t> block_sizes = {kMaxFrames})
{
    const std::vector<std::uint32_t> sizes(block_sizes);
    std::size_t offset = 0;
    std::size_t next = 0;

    while (offset < left.size()) {
        const auto remaining = static_cast<std::uint32_t>(left.size() - offset);
        const std::uint32_t frames = std::min(sizes[next % sizes.size()], remaining);
        ++next;

        const AudioBlock block{left.data() + offset, right.data() + offset,
                               frames, kRate};
        if (!processor.accepts(block))
            return false;

        processor.process(block);
        offset += frames;
    }

    return true;
}

// Steady-state gain in dB at frequency f, measured by processing a sine
// (after the filter has filled) and correlating over an integer number
// of periods. f must be a multiple of 5 Hz (9600-sample window).
double measured_gain_db(FirEqualizer& eq, double f)
{
    constexpr std::size_t window = 9600;
    const std::size_t warmup = eq.coefficients().size();
    const std::size_t length = warmup + window;
    constexpr double amplitude = 0.5;

    Signal left(length);
    for (std::size_t n = 0; n < length; ++n) {
        left[n] = static_cast<float>(amplitude * std::sin(
            2.0 * std::numbers::pi * f * static_cast<double>(n) / kRate));
    }
    Signal right = left;

    eq.reset();
    if (!run(eq, left, right))
        return -999.0;

    double s = 0.0;
    double c = 0.0;
    for (std::size_t n = warmup; n < length; ++n) {
        const double phase = 2.0 * std::numbers::pi * f * static_cast<double>(n) / kRate;
        s += static_cast<double>(left[n]) * std::sin(phase);
        c += static_cast<double>(left[n]) * std::cos(phase);
    }

    const double out_amplitude = 2.0 * std::sqrt(s * s + c * c) / window;
    return 20.0 * std::log10(out_amplitude / amplitude);
}

// ------------------------------------------------------------------
// Preparation and acceptance
// ------------------------------------------------------------------

void test_preparation()
{
    FirEqualizer eq;

    check(!eq.is_prepared() && eq.latency_samples() == 0
              && eq.coefficients().empty(),
          "Equalizer starts unprepared with no active filter");

    check(eq.prepare(kRate, kMaxFrames) && eq.is_prepared()
              && eq.last_error() == FirEqError::none,
          "Default equalizer prepares");

    check(eq.latency_samples() == 511 && eq.coefficients().size() == 1023,
          "Default latency is 511 samples (1023 taps)");

    Signal left(kMaxFrames + 1);
    Signal right(kMaxFrames + 1);

    check(eq.accepts({left.data(), right.data(), kMaxFrames, kRate}),
          "Block of max_frames accepted");
    check(!eq.accepts({left.data(), right.data(), kMaxFrames + 1, kRate}),
          "Block larger than max_frames rejected");
    check(!eq.accepts({left.data(), right.data(), kMaxFrames, 44100}),
          "Block with different sample rate rejected");

    FirEqualizer high_quality(make_config({{1000.0, 3.0, 1.0}}, 8191));
    check(high_quality.prepare(kRate, kMaxFrames)
              && high_quality.latency_samples() == 4095,
          "8191-tap option prepares with 4095-sample latency");
}

void test_invalid_preparation()
{
    FirEqualizer eq(make_config({{30000.0, 6.0, 1.0}}));

    check(eq.last_error() == FirEqError::none,
          "Constructor accepts sample-rate-independent config");

    check(!eq.prepare(kRate, kMaxFrames) && !eq.is_prepared()
              && eq.last_error() == FirEqError::frequency_above_nyquist,
          "Band above Nyquist fails preparation with reason");

    Signal left(16);
    Signal right(16);
    check(!eq.accepts({left.data(), right.data(), 16, kRate})
              && eq.latency_samples() == 0 && eq.coefficients().empty(),
          "Failed preparation exposes no active filter");

    check(eq.prepare(96000, kMaxFrames),
          "Same config prepares at 96 kHz (Nyquist 48 kHz)");

    FirEqualizer bad_taps(make_config({}, 1000));
    check(bad_taps.last_error() == FirEqError::tap_count_even
              && !bad_taps.prepare(kRate, kMaxFrames),
          "Invalid tap count fails preparation");

    check(!eq.prepare(0, kMaxFrames) && !eq.prepare(kRate, 0),
          "Zero sample rate or max frames fails preparation");
}

void test_set_config()
{
    FirEqualizer eq(make_config({{1000.0, 6.0, 1.0}}));
    static_cast<void>(eq.prepare(kRate, kMaxFrames));
    const std::vector<float> before(eq.coefficients().begin(),
                                    eq.coefficients().end());

    check(eq.set_config(make_config({{1000.0, 30.0, 1.0}})) == FirEqError::gain_invalid
              && eq.config().bands.at(0).gain_db == 6.0,
          "Invalid set_config rejected, stored config unchanged");

    check(eq.set_config(make_config({{1000.0, -6.0, 1.0}})) == FirEqError::none,
          "Valid set_config accepted");

    const bool unchanged = std::equal(before.begin(), before.end(),
                                      eq.coefficients().begin(),
                                      eq.coefficients().end());
    check(unchanged, "New config not applied until prepare() (no live swap)");

    static_cast<void>(eq.prepare(kRate, kMaxFrames));
    check(std::fabs(dsp::realised_response_db(eq.coefficients(), kRate, 1000.0) + 6.0) < 0.1,
          "New config active after prepare()");
}

// ------------------------------------------------------------------
// Processing
// ------------------------------------------------------------------

void test_unity()
{
    FirEqualizer eq;   // no bands
    static_cast<void>(eq.prepare(kRate, kMaxFrames));
    const std::uint32_t delay = eq.latency_samples();

    const Signal in_left = noise(4000, 1);
    const Signal in_right = noise(4000, 2);
    Signal left = in_left;
    Signal right = in_right;

    static_cast<void>(run(eq, left, right, {256, 17, 100}));

    bool exact = true;
    for (std::size_t n = 0; n < left.size(); ++n) {
        const float expected_l = n < delay ? 0.0F : in_left[n - delay];
        const float expected_r = n < delay ? 0.0F : in_right[n - delay];
        exact = exact && left[n] == expected_l && right[n] == expected_r;
    }

    check(exact, "0 dB EQ output is input delayed by exactly 511 samples");
}

void test_frequency_response_through_processing()
{
    struct Case {
        const char* name;
        std::vector<EqBand> bands;
        std::uint32_t taps;
        std::vector<double> freqs;
        double requested_tolerance_db;   // < 0: do not compare to request
    };

    const std::vector<Case> cases{
        {"+6 dB @1 kHz 1 oct", {{1000.0, 6.0, 1.0}}, 1023,
         {1000.0, 1415.0, 100.0, 8000.0}, 0.1},
        {"-9 dB @4 kHz 2 oct", {{4000.0, -9.0, 2.0}}, 1023,
         {4000.0, 2000.0, 8000.0, 250.0}, 0.05},
        {"narrow +12 dB @60 Hz 0.3 oct", {{60.0, 12.0, 0.3}}, 1023,
         {60.0, 100.0}, -1.0},
    };

    for (const Case& c : cases) {
        FirEqualizer eq(make_config(c.bands, c.taps));
        if (!eq.prepare(kRate, kMaxFrames)) {
            check(false, c.name);
            continue;
        }

        bool matches_realised = true;
        bool matches_requested = true;

        for (const double f : c.freqs) {
            const double measured = measured_gain_db(eq, f);
            const double realised = dsp::realised_response_db(eq.coefficients(), kRate, f);
            const double requested = dsp::requested_response_db(c.bands, f);

            std::printf("[INFO] %-30s f=%7.1f Hz  requested=%8.3f  realised=%8.3f  "
                        "measured=%8.3f dB\n",
                        c.name, f, requested, realised, measured);

            matches_realised = matches_realised && std::fabs(measured - realised) < 0.01;

            if (c.requested_tolerance_db >= 0.0)
                matches_requested = matches_requested
                    && std::fabs(measured - requested) < c.requested_tolerance_db;
        }

        std::printf("[INFO] %-30s report max |deviation| %.3f dB at %.1f Hz\n",
                    c.name, eq.measure_response().max_abs_deviation_db,
                    eq.measure_response().worst_frequency_hz);

        check(matches_realised,
              "Processed sine gain matches realised response within 0.01 dB");

        if (c.requested_tolerance_db >= 0.0)
            check(matches_requested,
                  "Processed sine gain matches requested response within tolerance");
        else
            check(std::fabs(measured_gain_db(eq, 60.0) - 12.0) > 6.0
                      && eq.measure_response().max_abs_deviation_db > 6.0,
                  "Narrow band shortfall is real in processing and in the report");
    }
}

void test_impulse_response_and_isolation()
{
    FirEqualizer eq(make_config({{1000.0, 6.0, 1.0}, {8000.0, -4.0, 1.5}}));
    static_cast<void>(eq.prepare(kRate, kMaxFrames));
    const auto h = eq.coefficients();

    Signal left(2048, 0.0F);
    Signal right(2048, 0.0F);
    left[0] = 1.0F;

    static_cast<void>(run(eq, left, right));

    bool equals_coefficients = true;
    for (std::size_t n = 0; n < left.size(); ++n) {
        const float expected = n < h.size() ? h[n] : 0.0F;
        equals_coefficients = equals_coefficients && left[n] == expected;
    }

    bool symmetric = true;
    for (std::size_t n = 0; n < h.size(); ++n)
        symmetric = symmetric && left[n] == left[h.size() - 1U - n];

    check(equals_coefficients, "Left impulse response equals the coefficients");
    check(symmetric, "Processed impulse response is symmetric");
    check(std::all_of(right.begin(), right.end(), [](float v) { return v == 0.0F; }),
          "Right channel stays exactly zero for left-only input");

    eq.reset();
    std::fill(left.begin(), left.end(), 0.0F);
    std::fill(right.begin(), right.end(), 0.0F);
    right[0] = 1.0F;
    static_cast<void>(run(eq, left, right));

    check(std::all_of(left.begin(), left.end(), [](float v) { return v == 0.0F; })
              && right[0] == h[0] && right[h.size() / 2U] == h[h.size() / 2U],
          "Left channel stays exactly zero for right-only input");
}

void test_block_independence()
{
    const auto config = make_config({{250.0, 5.0, 1.0}, {5000.0, -7.0, 2.0}});
    const Signal in_left = noise(6000, 11);
    const Signal in_right = noise(6000, 22);

    FirEqualizer whole(config);
    static_cast<void>(whole.prepare(kRate, kMaxFrames));
    Signal ref_left = in_left;
    Signal ref_right = in_right;
    static_cast<void>(run(whole, ref_left, ref_right, {256}));

    FirEqualizer split(config);
    static_cast<void>(split.prepare(kRate, kMaxFrames));
    Signal left = in_left;
    Signal right = in_right;
    static_cast<void>(run(split, left, right, {1, 7, 256, 3, 64, 255, 2}));

    check(left == ref_left && right == ref_right,
          "Irregular block sizes give bit-identical output (history preserved)");
}

void test_reset()
{
    const auto config = make_config({{1000.0, 6.0, 1.0}});

    FirEqualizer fresh(config);
    static_cast<void>(fresh.prepare(kRate, kMaxFrames));
    Signal ref_left(1500, 0.0F);
    Signal ref_right(1500, 0.0F);
    ref_left[0] = 1.0F;
    ref_right[0] = 1.0F;
    static_cast<void>(run(fresh, ref_left, ref_right));

    FirEqualizer eq(config);
    static_cast<void>(eq.prepare(kRate, kMaxFrames));
    Signal warm_left = noise(3000, 5);
    Signal warm_right = noise(3000, 6);
    static_cast<void>(run(eq, warm_left, warm_right));

    // Without reset: history from the noise leaks into the next block.
    Signal left(1500, 0.0F);
    Signal right(1500, 0.0F);
    left[0] = 1.0F;
    right[0] = 1.0F;
    static_cast<void>(run(eq, left, right));
    check(left != ref_left,
          "Without reset, previous history affects output (state kept)");

    static_cast<void>(run(eq, warm_left, warm_right));
    eq.reset();
    std::fill(left.begin(), left.end(), 0.0F);
    std::fill(right.begin(), right.end(), 0.0F);
    left[0] = 1.0F;
    right[0] = 1.0F;
    static_cast<void>(run(eq, left, right));

    check(left == ref_left && right == ref_right,
          "After reset, output is identical to a freshly prepared filter");
}

void test_stability()
{
    const auto config = make_config({{40.0, 24.0, 0.5},
                                     {160.0, 24.0, 0.5},
                                     {640.0, -24.0, 0.5},
                                     {2560.0, 24.0, 0.5},
                                     {10240.0, 24.0, 0.5},
                                     {20000.0, 24.0, 0.5}});

    FirEqualizer eq(config);
    if (!eq.prepare(kRate, kMaxFrames)) {
        check(false, "Extreme configuration prepares");
        return;
    }

    Signal left = noise(20000, 77, 1.0F);
    Signal right = noise(20000, 88, 1000.0F);
    static_cast<void>(run(eq, left, right));

    const auto finite = [](const Signal& s) {
        return std::all_of(s.begin(), s.end(), [](float v) { return std::isfinite(v); });
    };
    check(finite(left) && finite(right),
          "Extreme +/-24 dB EQ on full-scale and 1000x noise stays finite");

    // FIR: output must be exactly zero once the input has been zero for
    // `taps` samples.
    const std::size_t taps = eq.coefficients().size();
    Signal tail_left(taps + 500, 0.0F);
    Signal tail_right(taps + 500, 0.0F);
    static_cast<void>(run(eq, tail_left, tail_right));

    const bool zero_after = std::all_of(tail_left.begin() + static_cast<std::ptrdiff_t>(taps - 1U),
                                        tail_left.end(),
                                        [](float v) { return v == 0.0F; })
        && std::all_of(tail_right.begin() + static_cast<std::ptrdiff_t>(taps - 1U),
                       tail_right.end(),
                       [](float v) { return v == 0.0F; });
    check(zero_after, "Output decays to exact zero after taps-1 silent samples");
}

} // namespace

int main()
{
    test_preparation();
    test_invalid_preparation();
    test_set_config();
    test_unity();
    test_frequency_response_through_processing();
    test_impulse_response_and_isolation();
    test_block_independence();
    test_reset();
    test_stability();

    return ciayn::test::finish("CiAYN FIR equalizer");
}
