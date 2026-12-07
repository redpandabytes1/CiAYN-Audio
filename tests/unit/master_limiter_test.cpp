// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/master_limiter.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <vector>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::AudioProcessor;
using ciayn::dsp::LimiterError;
using ciayn::dsp::MasterLimiter;
using ciayn::dsp::MasterLimiterConfig;
using ciayn::test::check;

namespace dsp = ciayn::dsp;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 512;

// Documented sample-peak tolerance: |y| <= c * (1 + 1e-6).
constexpr double kCeilingTolerance = 1.0e-6;

constexpr float kFloatMax = std::numeric_limits<float>::max();
constexpr float kInfF = std::numeric_limits<float>::infinity();
constexpr float kNaNF = std::numeric_limits<float>::quiet_NaN();
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

using Signal = std::vector<float>;

MasterLimiterConfig make_config(double ceiling_db, double lookahead_ms,
                                double release_ms)
{
    MasterLimiterConfig config;
    config.ceiling_db = ceiling_db;
    config.lookahead_ms = lookahead_ms;
    config.release_ms = release_ms;
    return config;
}

Signal constant(std::size_t length, float value)
{
    return Signal(length, value);
}

// Deterministic noise in [-amplitude, amplitude].
Signal noise(std::size_t length, std::uint32_t seed, float amplitude)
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

// Processes through the AudioProcessor interface, with caller-side
// accepts() validation, splitting into the given (cycled) block sizes.
bool run(AudioProcessor& processor, std::uint32_t rate,
         Signal& left, Signal& right,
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
                               frames, rate};
        if (!processor.accepts(block))
            return false;

        processor.process(block);
        offset += frames;
    }
    return true;
}

bool run(AudioProcessor& processor, Signal& left, Signal& right,
         std::initializer_list<std::uint32_t> block_sizes = {kMaxFrames})
{
    return run(processor, kRate, left, right, block_sizes);
}

double ceiling_of(double ceiling_db)
{
    return std::pow(10.0, ceiling_db / 20.0);
}

double peak_of(const Signal& s)
{
    double peak = 0.0;
    for (const float v : s)
        peak = std::max(peak, std::fabs(static_cast<double>(v)));
    return peak;
}

bool all_finite(const Signal& s)
{
    return std::all_of(s.begin(), s.end(), [](float v) { return std::isfinite(v); });
}

bool within_ceiling(const Signal& s, double ceiling_linear)
{
    return peak_of(s) <= ceiling_linear * (1.0 + kCeilingTolerance);
}

// Brute-force reference: O(L) window maximum per frame, same envelope.
// Used to verify the monotonic-deque implementation bit for bit.
void reference_limiter(const MasterLimiterConfig& config, std::uint32_t rate,
                       Signal& left, Signal& right)
{
    const double fs = static_cast<double>(rate);
    const auto lookahead = static_cast<std::size_t>(
        std::llround(config.lookahead_ms * fs / 1000.0));
    const double c = std::pow(10.0, config.ceiling_db / 20.0);
    const double alpha = std::exp(-1.0 / (config.release_ms / 1000.0 * fs));

    const auto clean = [](float v) { return std::isfinite(v) ? v : 0.0F; };

    const Signal in_l = left;
    const Signal in_r = right;
    double gain = 1.0;

    for (std::size_t n = 0; n < left.size(); ++n) {
        float window_peak = 0.0F;
        for (std::size_t k = 0; k <= lookahead && k <= n; ++k) {
            const std::size_t j = n - k;
            window_peak = std::max({window_peak,
                                    std::fabs(clean(in_l[j])),
                                    std::fabs(clean(in_r[j]))});
        }

        const double wp = static_cast<double>(window_peak);
        const double required = wp > c ? c / wp : 1.0;

        if (required < gain)
            gain = required;
        else
            gain = std::min(1.0 - (1.0 - gain) * alpha, required);

        const float dl = n >= lookahead ? clean(in_l[n - lookahead]) : 0.0F;
        const float dr = n >= lookahead ? clean(in_r[n - lookahead]) : 0.0F;
        left[n] = static_cast<float>(static_cast<double>(dl) * gain);
        right[n] = static_cast<float>(static_cast<double>(dr) * gain);
    }
}

// ------------------------------------------------------------------
// Configuration, preparation and acceptance
// ------------------------------------------------------------------

void test_configuration()
{
    const MasterLimiterConfig defaults;
    check(defaults.ceiling_db == -1.0 && defaults.lookahead_ms == 5.0
              && defaults.release_ms == 100.0,
          "Defaults: -1 dBFS ceiling, 5 ms lookahead, 100 ms release");

    MasterLimiter limiter;
    check(!limiter.is_prepared() && limiter.latency_samples() == 0
              && limiter.gain() == 1.0 && limiter.metered_gain() == 1.0F,
          "Limiter starts unprepared at unity gain");

    std::printf("[INFO] std::atomic<float> metering lock-free at runtime: %s\n",
                std::atomic<float>{}.is_lock_free() ? "yes" : "no");

    check(limiter.prepare(kRate, kMaxFrames)
              && limiter.latency_samples() == 240
              && std::fabs(limiter.ceiling_linear() - ceiling_of(-1.0)) < 1e-15
              && std::fabs(limiter.release_coefficient()
                           - std::exp(-1.0 / 4800.0)) < 1e-15,
          "Prepared: 240-frame latency, linear ceiling and release alpha");

    bool ceiling_ok = true;
    for (const double v : {0.1, -12.1, kNaN, kInf, -kInf})
        ceiling_ok = ceiling_ok
            && dsp::validate_config(make_config(v, 5.0, 100.0)) == LimiterError::ceiling_invalid;
    check(ceiling_ok, "Invalid ceilings rejected (>0, <-12, non-finite)");

    bool lookahead_ok = true;
    for (const double v : {-0.1, 20.1, kNaN, kInf})
        lookahead_ok = lookahead_ok
            && dsp::validate_config(make_config(-1.0, v, 100.0)) == LimiterError::lookahead_invalid;
    check(lookahead_ok, "Invalid lookahead rejected (<0, >20 ms, non-finite)");

    bool release_ok = true;
    for (const double v : {0.0, 0.99, 2000.1, kNaN, kInf, -1.0})
        release_ok = release_ok
            && dsp::validate_config(make_config(-1.0, 5.0, v)) == LimiterError::release_invalid;
    check(release_ok, "Invalid release rejected (<1, >2000 ms, non-finite)");

    check(dsp::validate_config(make_config(0.0, 0.0, 1.0)) == LimiterError::none
              && dsp::validate_config(make_config(-12.0, 20.0, 2000.0)) == LimiterError::none,
          "Range limits accepted");

    bool names_ok = true;
    for (int e = 0; e <= static_cast<int>(LimiterError::release_invalid); ++e)
        names_ok = names_ok
            && std::strcmp(dsp::to_string(static_cast<LimiterError>(e)), "unknown") != 0;
    check(names_ok, "Every limiter error has a description");
}

void test_invalid_preparation()
{
    MasterLimiter bad(make_config(3.0, 5.0, 100.0));
    check(bad.last_error() == LimiterError::ceiling_invalid
              && !bad.prepare(kRate, kMaxFrames) && !bad.is_prepared()
              && bad.latency_samples() == 0,
          "Invalid configuration fails preparation");

    MasterLimiter limiter;
    check(limiter.set_config(make_config(-1.0, 25.0, 100.0)) == LimiterError::lookahead_invalid
              && limiter.config().lookahead_ms == 5.0,
          "Invalid set_config keeps stored configuration");

    check(limiter.set_config(make_config(-3.0, 0.0, 50.0)) == LimiterError::none
              && !limiter.is_prepared(),
          "Valid set_config stored, applied at next prepare()");

    check(limiter.prepare(kRate, kMaxFrames) && limiter.latency_samples() == 0
              && std::fabs(limiter.ceiling_linear() - ceiling_of(-3.0)) < 1e-15,
          "New configuration active after prepare()");

    check(!limiter.prepare(800000, kMaxFrames)
              && limiter.last_error() == LimiterError::sample_rate_invalid
              && !limiter.is_prepared(),
          "Sample rate above 768 kHz fails preparation");

    check(!limiter.prepare(0, kMaxFrames) && !limiter.prepare(kRate, 0),
          "Zero sample rate or max frames fails preparation");
}

void test_acceptance()
{
    MasterLimiter limiter;
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));

    Signal left(kMaxFrames + 1);
    Signal right(kMaxFrames + 1);

    check(limiter.accepts({left.data(), right.data(), kMaxFrames, kRate}),
          "Block of max_frames at prepared rate accepted");
    check(!limiter.accepts({left.data(), right.data(), kMaxFrames, 44100}),
          "Wrong sample rate rejected");
    check(!limiter.accepts({left.data(), right.data(), kMaxFrames + 1, kRate}),
          "Excessive block size rejected");
}

// ------------------------------------------------------------------
// Limiting behaviour
// ------------------------------------------------------------------

void test_below_ceiling()
{
    MasterLimiter limiter;   // -1 dBFS = 0.891
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    const std::uint32_t delay = limiter.latency_samples();

    const Signal in_l = noise(5000, 1, 0.8F);
    const Signal in_r = noise(5000, 2, 0.8F);
    Signal left = in_l;
    Signal right = in_r;
    static_cast<void>(run(limiter, left, right, {512, 33, 100}));

    bool exact = true;
    for (std::size_t n = 0; n < left.size(); ++n) {
        const float el = n < delay ? 0.0F : in_l[n - delay];
        const float er = n < delay ? 0.0F : in_r[n - delay];
        exact = exact && left[n] == el && right[n] == er;
    }

    check(exact, "Below ceiling: output is input delayed by 240 frames, bit-exact");
    check(limiter.gain() == 1.0 && limiter.metered_gain() == 1.0F,
          "Below ceiling: no gain reduction");
}

void test_peaks_limited()
{
    MasterLimiter limiter;
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    const double c = limiter.ceiling_linear();
    const std::uint32_t delay = limiter.latency_samples();

    Signal left = noise(4000, 3, 0.2F);
    Signal right = noise(4000, 4, 0.2F);
    left[1000] = 3.0F;
    right[2000] = -5.0F;

    static_cast<void>(run(limiter, left, right));

    check(within_ceiling(left, c) && within_ceiling(right, c),
          "Positive and negative peaks held within ceiling tolerance");

    const double pos = static_cast<double>(left[1000 + delay]);
    const double neg = static_cast<double>(right[2000 + delay]);
    check(std::fabs(pos - c) <= c * kCeilingTolerance
              && std::fabs(neg + c) <= c * kCeilingTolerance,
          "Peaks land on +/-ceiling with sign preserved");
}

void test_lookahead_anticipation()
{
    MasterLimiter limiter;   // L = 240
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    const std::uint32_t lookahead = limiter.latency_samples();
    const double c = limiter.ceiling_linear();

    constexpr std::size_t spike = 1000;
    Signal left = constant(3000, 0.5F);
    Signal right = constant(3000, 0.5F);
    left[spike] = 2.0F;
    right[spike] = 2.0F;

    static_cast<void>(run(limiter, left, right));

    const double reduced = c / 2.0;
    const auto at = [](const Signal& s, std::size_t n) { return static_cast<double>(s[n]); };

    bool before = true;
    for (std::size_t t = lookahead; t < spike; ++t)
        before = before && left[t] == 0.5F;

    bool ducked = true;
    for (std::size_t t = spike; t < spike + lookahead; ++t)
        ducked = ducked && std::fabs(at(left, t) - 0.5 * reduced) < 1e-7;

    check(before, "Unity gain until the spike enters the lookahead window");
    check(ducked,
          "Gain reduced immediately, L frames before the spike reaches the output");
    check(std::fabs(at(left, spike + lookahead) - c) <= c * kCeilingTolerance,
          "Spike output exactly at the ceiling");
    check(at(left, spike + lookahead + 1) > 0.5 * reduced
              && at(left, spike + lookahead + 1) < 0.5,
          "Release begins on the frame after the spike is output");
}

void test_stereo_link()
{
    for (const bool spike_left : {true, false}) {
        MasterLimiter limiter;
        static_cast<void>(limiter.prepare(kRate, kMaxFrames));
        const std::uint32_t lookahead = limiter.latency_samples();

        constexpr std::size_t spike = 800;
        Signal left = constant(2500, 0.5F);
        Signal right = constant(2500, 0.25F);
        (spike_left ? left : right)[spike] = 4.0F;

        static_cast<void>(run(limiter, left, right));

        // Same gain on both channels: right/left == 0.25/0.5 on every frame
        // that does not carry the spike itself.
        bool linked = true;
        bool reduced = false;
        for (std::size_t t = lookahead; t < left.size(); ++t) {
            if (t == spike + lookahead)
                continue;
            const double ratio = static_cast<double>(right[t]) / static_cast<double>(left[t]);
            linked = linked && std::fabs(ratio - 0.5) < 1e-6;
            reduced = reduced || (spike_left ? right[t] < 0.24F : left[t] < 0.49F);
        }

        check(linked && reduced,
              spike_left ? "Left-only peak reduces both channels by the same gain"
                         : "Right-only peak reduces both channels by the same gain");
    }
}

void test_release()
{
    const double release_ms = 10.0;   // tau = 480 frames at 48 kHz
    const double alpha = std::exp(-1.0 / (release_ms / 1000.0 * kRate));

    for (const double lookahead_ms : {0.0, 5.0}) {
        MasterLimiter limiter(make_config(-1.0, lookahead_ms, release_ms));
        static_cast<void>(limiter.prepare(kRate, kMaxFrames));
        const std::uint32_t lookahead = limiter.latency_samples();
        const double g0 = limiter.ceiling_linear() / 2.0;

        constexpr std::size_t total = 6000;
        Signal input = constant(total, 0.1F);
        input[0] = 2.0F;

        // One frame per block so gain() can be sampled every frame.
        std::vector<double> gains;
        gains.reserve(total);
        for (std::size_t n = 0; n < total; ++n) {
            Signal l{input[n]};
            Signal r{input[n]};
            static_cast<void>(run(limiter, l, r, {1}));
            gains.push_back(limiter.gain());
        }

        bool held = true;
        for (std::size_t n = 0; n <= lookahead; ++n)
            held = held && gains[n] == g0;

        bool follows = true;
        bool monotonic = true;
        for (std::size_t j = 1; lookahead + j < total; ++j) {
            const double expected =
                1.0 - (1.0 - g0) * std::pow(alpha, static_cast<double>(j));
            follows = follows && std::fabs(gains[lookahead + j] - expected) < 1e-9;
            monotonic = monotonic && gains[lookahead + j] >= gains[lookahead + j - 1];
        }

        const double after_10_tau = gains[lookahead + 4800];

        std::printf("[INFO] Release (lookahead %.0f ms): g0=%.6f, gain after tau=%.6f "
                    "(expected %.6f), after 10 tau=%.7f\n",
                    lookahead_ms, g0, gains[lookahead + 480],
                    1.0 - (1.0 - g0) * std::exp(-1.0), after_10_tau);

        check(held, lookahead_ms == 0.0
                        ? "Release: gain held only on the peak frame (L = 0)"
                        : "Release: gain held for L+1 frames while peak in window");
        check(follows && monotonic,
              lookahead_ms == 0.0
                  ? "Release follows 1-(1-g0)*alpha^n within 1e-9 (L = 0)"
                  : "Release follows 1-(1-g0)*alpha^n within 1e-9 (L = 240)");
        check(after_10_tau > 0.9999, "Gain above 0.9999 after 10 time constants");
    }
}

void test_release_capped_at_required()
{
    MasterLimiter limiter(make_config(-1.0, 0.0, 5.0));
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    // The limiter divides by the float peak promoted to double.
    const double required = limiter.ceiling_linear() / static_cast<double>(1.2F);

    bool capped = true;
    bool reaches = false;
    for (std::size_t n = 0; n < 4000; ++n) {
        Signal l{n == 0 ? 4.0F : 1.2F};
        Signal r{0.0F};
        static_cast<void>(run(limiter, l, r, {1}));

        if (n > 0) {
            capped = capped && limiter.gain() <= required;
            reaches = reaches || limiter.gain() == required;
        }
    }

    check(capped, "Release never raises gain above the required safe gain");
    check(reaches, "Release settles exactly on the required gain");
}

void test_zero_lookahead()
{
    MasterLimiter limiter(make_config(-1.0, 0.0, 100.0));
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    const double c = limiter.ceiling_linear();

    Signal left = noise(3000, 9, 0.3F);
    Signal right = noise(3000, 10, 0.3F);
    left[0] = 0.25F;
    left[500] = 6.0F;
    right[1500] = -3.0F;

    static_cast<void>(run(limiter, left, right));

    check(limiter.latency_samples() == 0 && left[0] == 0.25F,
          "Zero lookahead: no delay, first frame passes immediately");
    check(std::fabs(static_cast<double>(left[500]) - c) <= c * kCeilingTolerance
              && std::fabs(static_cast<double>(right[1500]) + c) <= c * kCeilingTolerance,
          "Zero lookahead: peaks limited on the same frame");
    check(within_ceiling(left, c) && within_ceiling(right, c),
          "Zero lookahead: whole output within ceiling tolerance");
}

void test_first_frames_silent()
{
    MasterLimiter limiter;   // L = 240
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));

    Signal left = noise(1000, 21, 3.0F);
    Signal right = noise(1000, 22, 3.0F);
    static_cast<void>(run(limiter, left, right));

    const bool silent = std::all_of(left.begin(), left.begin() + 240,
                                    [](float v) { return v == 0.0F; })
        && std::all_of(right.begin(), right.begin() + 240,
                       [](float v) { return v == 0.0F; });

    check(silent && left[240] != 0.0F,
          "First L output frames are silence (initial delay line)");
}

// ------------------------------------------------------------------
// State, blocks and reset
// ------------------------------------------------------------------

void test_blocks_and_reference()
{
    const MasterLimiterConfig config = make_config(-1.0, 5.0, 50.0);
    const Signal in_l = noise(20000, 31, 2.5F);
    const Signal in_r = noise(20000, 32, 1.5F);

    MasterLimiter whole(config);
    static_cast<void>(whole.prepare(kRate, kMaxFrames));
    Signal ref_l = in_l;
    Signal ref_r = in_r;
    static_cast<void>(run(whole, ref_l, ref_r, {512}));

    MasterLimiter split(config);
    static_cast<void>(split.prepare(kRate, kMaxFrames));
    Signal l = in_l;
    Signal r = in_r;
    static_cast<void>(run(split, l, r, {1, 7, 512, 3, 240, 241, 64, 2}));

    check(l == ref_l && r == ref_r,
          "Irregular block sizes bit-identical to 512-frame blocks");

    Signal brute_l = in_l;
    Signal brute_r = in_r;
    reference_limiter(config, kRate, brute_l, brute_r);

    check(ref_l == brute_l && ref_r == brute_r,
          "Monotonic deque matches brute-force window maximum bit for bit");
}

void test_reset()
{
    const MasterLimiterConfig config;

    MasterLimiter fresh(config);
    static_cast<void>(fresh.prepare(kRate, kMaxFrames));
    Signal ref_l = noise(3000, 41, 2.0F);
    Signal ref_r = noise(3000, 42, 2.0F);
    const Signal probe_l = ref_l;
    const Signal probe_r = ref_r;
    static_cast<void>(run(fresh, ref_l, ref_r));

    MasterLimiter limiter(config);
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    Signal warm_l = noise(5000, 43, 4.0F);
    Signal warm_r = noise(5000, 44, 4.0F);
    static_cast<void>(run(limiter, warm_l, warm_r));

    Signal l = probe_l;
    Signal r = probe_r;
    static_cast<void>(run(limiter, l, r));
    check(l != ref_l, "Without reset, delay and gain state carry over");

    limiter.reset();
    check(limiter.gain() == 1.0 && limiter.metered_gain() == 1.0F,
          "Reset restores unity gain");

    l = probe_l;
    r = probe_r;
    static_cast<void>(run(limiter, l, r));
    check(l == ref_l && r == ref_r,
          "After reset, output bit-identical to a freshly prepared limiter");
}

void test_metering()
{
    MasterLimiter limiter;
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));

    Signal left = constant(512, 0.2F);
    Signal right = constant(512, 0.2F);
    left[500] = 3.0F;
    static_cast<void>(run(limiter, left, right));

    check(limiter.metered_gain() == static_cast<float>(limiter.gain())
              && limiter.metered_gain() < 1.0F,
          "metered_gain() publishes end-of-block gain");
}

// ------------------------------------------------------------------
// Robustness
// ------------------------------------------------------------------

void test_non_finite_input()
{
    MasterLimiter limiter;   // L = 240
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    const std::uint32_t lookahead = limiter.latency_samples();

    Signal left = constant(2000, 0.5F);
    Signal right = constant(2000, 0.5F);
    left[300] = kNaNF;
    left[400] = kInfF;
    right[500] = -kInfF;
    right[600] = kNaNF;

    static_cast<void>(run(limiter, left, right));

    check(all_finite(left) && all_finite(right),
          "NaN and infinity never reach the output");
    check(left[300 + lookahead] == 0.0F && left[400 + lookahead] == 0.0F
              && right[500 + lookahead] == 0.0F && right[600 + lookahead] == 0.0F,
          "Non-finite samples are output as silence");
    check(limiter.gain() == 1.0 && left[1500] == 0.5F && right[1500] == 0.5F,
          "Non-finite samples do not cause gain reduction");
}

void test_extreme_levels()
{
    MasterLimiter limiter;
    static_cast<void>(limiter.prepare(kRate, kMaxFrames));
    const double c = limiter.ceiling_linear();

    Signal left = noise(10000, 51, 1.0e6F);
    Signal right(10000);
    for (std::size_t n = 0; n < right.size(); ++n)
        right[n] = (n % 2 == 0) ? kFloatMax : -kFloatMax;

    static_cast<void>(run(limiter, left, right));

    check(all_finite(left) && all_finite(right),
          "1e6 noise and +/-FLT_MAX produce finite output");
    check(within_ceiling(left, c) && within_ceiling(right, c),
          "Extreme levels held within ceiling tolerance");
}

// Ceiling compliance across sample rates, configurations and signals,
// including decreasing runs that drive the deque's worst case.
void test_ceiling_compliance()
{
    std::vector<Signal> signals;

    signals.push_back(noise(12000, 61, 4.0F));

    Signal sine(12000);
    for (std::size_t n = 0; n < sine.size(); ++n)
        sine[n] = static_cast<float>(3.0 * std::sin(
            2.0 * std::numbers::pi * 997.0 * static_cast<double>(n) / 48000.0));
    signals.push_back(sine);

    Signal bursts(12000, 0.0F);
    for (std::size_t n = 0; n < bursts.size(); ++n)
        bursts[n] = ((n / 300) % 3 == 0) ? ((n / 7) % 2 == 0 ? 2.0F : -2.0F) : 0.05F;
    signals.push_back(bursts);

    Signal impulses = noise(12000, 62, 0.3F);
    for (std::size_t n = 37; n < impulses.size(); n += 911)
        impulses[n] = (n % 2 == 0) ? 8.0F : -8.0F;
    signals.push_back(impulses);

    Signal steps(12000);
    for (std::size_t n = 0; n < steps.size(); ++n)
        steps[n] = static_cast<float>(0.25 * static_cast<double>((n / 1500) % 8));
    signals.push_back(steps);

    // Strictly decreasing runs of ~1000 frames followed by a larger peak:
    // forces many back-pops in a single insertion.
    Signal worst(12000);
    for (std::size_t n = 0; n < worst.size(); ++n) {
        const std::size_t phase = n % 1001;
        worst[n] = phase == 1000
            ? 10.0F
            : 5.0F - 4.0F * static_cast<float>(phase) / 1000.0F;
    }
    signals.push_back(worst);

    std::size_t runs = 0;
    std::size_t failures = 0;
    std::size_t reference_mismatches = 0;
    double worst_ratio = 0.0;

    for (const std::uint32_t rate : {44100U, 48000U, 96000U}) {
        for (const double lookahead : {0.0, 5.0, 20.0}) {
            for (const double ceiling : {0.0, -1.0, -12.0}) {
                for (const double release : {1.0, 100.0, 2000.0}) {
                    const auto config = make_config(ceiling, lookahead, release);

                    for (std::size_t s = 0; s < signals.size(); ++s) {
                        MasterLimiter limiter(config);
                        static_cast<void>(limiter.prepare(rate, kMaxFrames));
                        const double c = limiter.ceiling_linear();

                        Signal left = signals[s];
                        Signal right = signals[(s + 1) % signals.size()];
                        const Signal in_l = left;
                        const Signal in_r = right;
                        static_cast<void>(run(limiter, rate, left, right, {512, 100, 1}));

                        worst_ratio = std::max({worst_ratio,
                                                peak_of(left) / c, peak_of(right) / c});
                        if (!within_ceiling(left, c) || !within_ceiling(right, c)
                            || !all_finite(left) || !all_finite(right)) {
                            ++failures;
                        }

                        // Cross-check the deque against brute force on a subset.
                        if (rate == 48000U && release == 100.0 && ceiling == -1.0) {
                            Signal bl = in_l;
                            Signal br = in_r;
                            reference_limiter(config, rate, bl, br);
                            if (bl != left || br != right)
                                ++reference_mismatches;
                        }

                        ++runs;
                    }
                }
            }
        }
    }

    std::printf("[INFO] Ceiling sweep: %zu runs, worst |y|/ceiling = %.9f "
                "(tolerance 1 + %.0e)\n", runs, worst_ratio, kCeilingTolerance);

    check(failures == 0, "Ceiling sweep: every output within c*(1+1e-6) and finite");
    check(reference_mismatches == 0,
          "Ceiling sweep subset: deque matches brute force bit for bit");
}

} // namespace

int main()
{
    test_configuration();
    test_invalid_preparation();
    test_acceptance();
    test_below_ceiling();
    test_peaks_limited();
    test_lookahead_anticipation();
    test_stereo_link();
    test_release();
    test_release_capped_at_required();
    test_zero_lookahead();
    test_first_frames_silent();
    test_blocks_and_reference();
    test_reset();
    test_metering();
    test_non_finite_input();
    test_extreme_levels();
    test_ceiling_compliance();

    return ciayn::test::finish("CiAYN MasterLimiter");
}
