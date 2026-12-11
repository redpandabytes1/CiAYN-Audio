// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/differential_surround.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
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
using ciayn::dsp::DifferentialSurround;
using ciayn::dsp::DifferentialSurroundConfig;
using ciayn::dsp::SurroundError;
using ciayn::test::check;

namespace dsp = ciayn::dsp;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 512;
constexpr double kPi = std::numbers::pi;

using Signal = std::vector<float>;

DifferentialSurroundConfig make_config(double width, double depth)
{
    DifferentialSurroundConfig config;
    config.width = width;
    config.depth = depth;
    return config;
}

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

Signal scaled(const Signal& s, float factor)
{
    Signal out(s.size());
    for (std::size_t i = 0; i < s.size(); ++i)
        out[i] = factor * s[i];
    return out;
}

bool run(AudioProcessor& processor, Signal& left, Signal& right,
         std::initializer_list<std::uint32_t> block_sizes = {kMaxFrames},
         std::uint32_t rate = kRate)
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

// Mono-sum tolerance: each output is rounded once from double, so
// |(L_out + R_out) - (L_in + R_in)| <= 2^-24 (|L_out| + |R_out|);
// the tests allow twice that.
bool mono_sum_preserved(const Signal& in_l, const Signal& in_r,
                        const Signal& out_l, const Signal& out_r)
{
    for (std::size_t i = 0; i < in_l.size(); ++i) {
        const double sum_in = static_cast<double>(in_l[i]) + static_cast<double>(in_r[i]);
        const double sum_out = static_cast<double>(out_l[i]) + static_cast<double>(out_r[i]);
        const double bound = std::ldexp(1.0, -23)
            * (std::fabs(static_cast<double>(out_l[i])) + std::fabs(static_cast<double>(out_r[i])))
            + 1.0e-30;
        if (std::fabs(sum_out - sum_in) > bound)
            return false;
    }
    return true;
}

// Zero-lag correlation and side/mid energy ratio, skipping a transient.
struct Stats {
    double correlation;
    double side_to_mid;
    double power;
};

Stats stats(const Signal& l, const Signal& r, std::size_t skip)
{
    double sll = 0.0, srr = 0.0, slr = 0.0, smm = 0.0, sss = 0.0;
    for (std::size_t i = skip; i < l.size(); ++i) {
        const double a = l[i];
        const double b = r[i];
        sll += a * a;
        srr += b * b;
        slr += a * b;
        smm += 0.25 * (a + b) * (a + b);
        sss += 0.25 * (a - b) * (a - b);
    }
    const auto n = static_cast<double>(l.size() - skip);
    return {slr / std::sqrt(sll * srr), sss / smm, (sll + srr) / n};
}

// Analytic phase (radians) of the prepared all-pass cascade at f.
double cascade_phase(const DifferentialSurround& p, double f, double fs = kRate)
{
    const double w = 2.0 * kPi * f / fs;
    const std::complex<double> z1 = std::polar(1.0, -w);
    std::complex<double> h = 1.0;
    for (const double c : p.coefficients())
        h *= (c + z1) / (1.0 + c * z1);
    return std::arg(h);
}

double cascade_phase_unwrapped(const DifferentialSurround& p, double f)
{
    // Sum of section phases (each in (-pi, 0]) avoids wrapping.
    const double w = 2.0 * kPi * f / kRate;
    const std::complex<double> z1 = std::polar(1.0, -w);
    double phase = 0.0;
    for (const double c : p.coefficients())
        phase += std::arg((c + z1) / (1.0 + c * z1));
    return phase;
}

// ------------------------------------------------------------------
// Configuration
// ------------------------------------------------------------------

void test_configuration()
{
    const DifferentialSurroundConfig defaults;
    check(defaults.width == 1.0 && defaults.depth == 0.0,
          "Defaults: width 1.0, depth 0.0");

    bool width_ok = true;
    for (const double w : {-0.01, 5.01, std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()})
        width_ok = width_ok
            && dsp::validate_config(make_config(w, 0.0)) == SurroundError::width_invalid;
    check(width_ok, "Invalid width rejected (<0, >5, non-finite)");

    bool depth_ok = true;
    for (const double d : {-0.01, 1.01, std::numeric_limits<double>::quiet_NaN(),
                           -std::numeric_limits<double>::infinity()})
        depth_ok = depth_ok
            && dsp::validate_config(make_config(1.0, d)) == SurroundError::depth_invalid;
    check(depth_ok, "Invalid depth rejected (<0, >1, non-finite)");

    check(dsp::validate_config(make_config(0.0, 0.0)) == SurroundError::none
              && dsp::validate_config(make_config(2.0, 1.0)) == SurroundError::none
              && dsp::validate_config(make_config(5.0, 1.0)) == SurroundError::none,
          "Range limits accepted");

    DifferentialSurround bad(make_config(5.5, 0.0));
    check(bad.last_error() == SurroundError::width_invalid
              && !bad.prepare(kRate, kMaxFrames) && !bad.is_prepared(),
          "Invalid configuration fails preparation");

    DifferentialSurround surround;
    check(surround.set_config(make_config(1.0, 2.0)) == SurroundError::depth_invalid
              && surround.config().depth == 0.0,
          "Invalid set_config keeps stored configuration");
    check(surround.set_config(make_config(1.5, 0.5)) == SurroundError::none
              && surround.prepare(kRate, kMaxFrames)
              && !surround.is_bypassed() && surround.allpass_active(),
          "Valid set_config applied at prepare()");

    bool names_ok = true;
    for (int e = 0; e <= static_cast<int>(SurroundError::depth_invalid); ++e)
        names_ok = names_ok
            && std::strcmp(dsp::to_string(static_cast<SurroundError>(e)), "unknown") != 0;
    check(names_ok, "Every surround error has a description");
}

void test_acceptance()
{
    DifferentialSurround surround(make_config(1.5, 0.5));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    Signal l(kMaxFrames + 1);
    Signal r(kMaxFrames + 1);
    check(surround.accepts({l.data(), r.data(), kMaxFrames, kRate}),
          "Block of max_frames accepted");
    check(!surround.accepts({l.data(), r.data(), kMaxFrames, 44100}),
          "Wrong sample rate rejected");
    check(!surround.accepts({l.data(), r.data(), kMaxFrames + 1, kRate}),
          "Excessive block size rejected");
    check(!surround.prepare(0, kMaxFrames) && !surround.prepare(kRate, 0),
          "Zero sample rate or max frames fails preparation");
}

// ------------------------------------------------------------------
// Width and transparency
// ------------------------------------------------------------------

void test_default_bypass()
{
    DifferentialSurround surround;
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    const Signal in_l = noise(4000, 1);
    const Signal in_r = noise(4000, 2);
    Signal l = in_l;
    Signal r = in_r;
    static_cast<void>(run(surround, l, r));

    check(surround.is_bypassed() && !surround.allpass_active()
              && surround.latency_samples() == 0,
          "Defaults prepare an exact bypass with zero latency");
    check(l == in_l && r == in_r, "Default processing is bit-identical");
}

void test_width_zero()
{
    DifferentialSurround surround(make_config(0.0, 0.0));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    const Signal in_l = noise(4000, 3);
    const Signal in_r = noise(4000, 4);
    Signal l = in_l;
    Signal r = in_r;
    static_cast<void>(run(surround, l, r));

    bool mono = true;
    for (std::size_t i = 0; i < l.size(); ++i) {
        const auto mid = static_cast<float>(
            0.5 * (static_cast<double>(in_l[i]) + static_cast<double>(in_r[i])));
        mono = mono && l[i] == mid && r[i] == mid;
    }
    check(mono, "Width 0: both outputs equal the mid signal exactly");

    DifferentialSurround dispersed(make_config(0.0, 1.0));
    static_cast<void>(dispersed.prepare(kRate, kMaxFrames));
    Signal l2 = in_l;
    Signal r2 = in_r;
    static_cast<void>(run(dispersed, l2, r2));
    check(l2 == l && r2 == r, "Width 0 with depth 1: still exact mid (side removed)");
}

void test_width_unity_with_depth()
{
    DifferentialSurround surround(make_config(1.0, 0.7));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    const Signal in_l = noise(48000, 5);
    const Signal in_r = noise(48000, 6);
    Signal l = in_l;
    Signal r = in_r;
    static_cast<void>(run(surround, l, r));

    const Stats in = stats(in_l, in_r, 2000);
    const Stats out = stats(l, r, 2000);

    check(!surround.is_bypassed() && mono_sum_preserved(in_l, in_r, l, r),
          "Width 1, depth 0.7: mono sum preserved within 2^-23 relative");
    check(std::fabs(out.side_to_mid / in.side_to_mid - 1.0) < 0.01
              && std::fabs(out.power / in.power - 1.0) < 0.01,
          "Width 1, depth 0.7: side energy and total power preserved within 1%");
}

void test_width_enhancement()
{
    DifferentialSurround surround(make_config(2.0, 0.0));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    const Signal x = noise(20000, 7);
    const Signal y = noise(20000, 8);
    Signal in_l(x.size());
    Signal in_r(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        in_l[i] = 0.6F * x[i] + 0.2F * y[i];
        in_r[i] = 0.6F * x[i] - 0.2F * y[i];
    }

    Signal l = in_l;
    Signal r = in_r;
    static_cast<void>(run(surround, l, r));

    bool exact = true;
    for (std::size_t i = 0; i < l.size(); ++i) {
        const double a = in_l[i];
        const double b = in_r[i];
        const double mid = 0.5 * (a + b);
        const double side = 2.0 * (0.5 * (a - b));
        exact = exact && l[i] == static_cast<float>(mid + side)
            && r[i] == static_cast<float>(mid - side);
    }

    const Stats in = stats(in_l, in_r, 0);
    const Stats out = stats(l, r, 0);
    std::printf("[INFO] Width 2: side/mid %.4f -> %.4f, L/R correlation %.4f -> %.4f\n",
                in.side_to_mid, out.side_to_mid, in.correlation, out.correlation);

    check(exact, "Width 2: output equals M +/- 2S exactly (rounded once)");
    check(std::fabs(out.side_to_mid / in.side_to_mid - 4.0) < 1e-4,
          "Width 2: side-to-mid energy ratio x4");
    check(mono_sum_preserved(in_l, in_r, l, r), "Width 2: mono sum preserved");
}

void test_mono_input()
{
    bool ok = true;
    for (const double width : {0.0, 0.5, 1.0, 1.7, 2.0}) {
        for (const double depth : {0.0, 0.2, 1.0}) {
            DifferentialSurround surround(make_config(width, depth));
            static_cast<void>(surround.prepare(kRate, kMaxFrames));

            const Signal mono = noise(6000, 9);
            Signal l = mono;
            Signal r = mono;
            static_cast<void>(run(surround, l, r, {512, 77}));

            ok = ok && l == mono && r == mono;
        }
    }
    check(ok, "Mono input stays bit-exact mono for all width/depth (fresh state)");
}

void test_tail_after_stereo()
{
    DifferentialSurround surround(make_config(1.5, 1.0));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    Signal l = noise(4000, 10);
    Signal r = noise(4000, 11);
    static_cast<void>(run(surround, l, r));

    // Switch to mono: the side output is only the decaying tail of the
    // previous side signal.
    const Signal mono = noise(30000, 12);
    l = mono;
    r = mono;
    static_cast<void>(run(surround, l, r));

    double early = 0.0;
    double after_2000 = 0.0;
    std::size_t exact_from = 0;   // first frame after the last non-mono frame
    for (std::size_t i = 0; i < l.size(); ++i) {
        const double diff = std::fabs(static_cast<double>(l[i]) - static_cast<double>(r[i]));
        if (i < 100)
            early = std::max(early, diff);
        if (i >= 2000)
            after_2000 = std::max(after_2000, diff);
        if (diff != 0.0)
            exact_from = i + 1;
    }

    std::printf("[INFO] All-pass tail after stereo->mono: max |L-R| first 100 frames %.3e, "
                "after 2000 frames %.3e, exactly mono from frame %zu\n",
                early, after_2000, exact_from);

    check(early > 0.0 && after_2000 < 1.0e-6,
          "Side tail after stereo content decays (no new side content)");
    check(exact_from < 20000, "Output becomes exactly mono once the tail is flushed");
}

// After stereo content followed by silence, the all-pass tail must reach
// exact zero and never emit subnormal floats (state flush below 1e-30).
void test_silence_tail_flushed()
{
    DifferentialSurround surround(make_config(1.0, 1.0));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));

    Signal l = noise(4000, 29);
    Signal r = noise(4000, 30);
    static_cast<void>(run(surround, l, r));

    Signal sl(40000, 0.0F);
    Signal sr(40000, 0.0F);
    static_cast<void>(run(surround, sl, sr));

    std::size_t subnormals = 0;
    std::size_t zero_from = 0;
    for (std::size_t i = 0; i < sl.size(); ++i) {
        for (const float v : {sl[i], sr[i]})
            if (std::fpclassify(v) == FP_SUBNORMAL)
                ++subnormals;
        if (sl[i] != 0.0F || sr[i] != 0.0F)
            zero_from = i + 1;
    }

    std::printf("[INFO] Silence after stereo: exact zero from frame %zu, subnormal outputs %zu\n",
                zero_from, subnormals);
    check(subnormals == 0 && zero_from < 20000,
          "Silence tail reaches exact zero with no subnormal output (state flush)");
}

void test_mono_sum_sweep()
{
    const Signal in_l = noise(10000, 13);
    const Signal in_r = noise(10000, 14, 0.7F);

    bool ok = true;
    for (const double width : {0.0, 0.5, 1.0, 1.5, 2.0}) {
        for (const double depth : {0.0, 0.3, 1.0}) {
            DifferentialSurround surround(make_config(width, depth));
            static_cast<void>(surround.prepare(kRate, kMaxFrames));
            Signal l = in_l;
            Signal r = in_r;
            static_cast<void>(run(surround, l, r));
            ok = ok && mono_sum_preserved(in_l, in_r, l, r);
        }
    }
    check(ok, "L_out + R_out == L_in + R_in within 2^-23 relative (15 configs)");
}

// ------------------------------------------------------------------
// All-pass network
// ------------------------------------------------------------------

void test_allpass_magnitude()
{
    bool unit = true;
    bool stable = true;
    for (const std::uint32_t rate : {44100U, 48000U, 96000U}) {
        for (const double depth : {0.001, 0.25, 0.5, 1.0}) {
            DifferentialSurround surround(make_config(1.0, depth));
            static_cast<void>(surround.prepare(rate, kMaxFrames));

            for (const double c : surround.coefficients()) {
                stable = stable && std::fabs(c) <= DifferentialSurround::max_abs_coefficient;
                for (int k = 0; k < 200; ++k) {
                    const double w = kPi * (static_cast<double>(k) + 0.5) / 200.0;
                    const std::complex<double> z1 = std::polar(1.0, -w);
                    unit = unit && std::fabs(std::abs((c + z1) / (1.0 + c * z1)) - 1.0) < 1e-12;
                }
            }
        }
    }
    check(unit, "Every section has |H| = 1 within 1e-12 (200 freqs, 12 configs)");
    check(stable, "Every coefficient satisfies |c| <= 0.9999 (strictly stable)");

    // Tiny depth pushes every break frequency to Nyquist (c -> 1): the
    // documented clamp must keep all poles strictly inside the unit circle.
    bool clamped = true;
    for (const std::uint32_t rate : {44100U, 48000U, 192000U}) {
        DifferentialSurround tiny(make_config(1.0, 1.0e-9));
        static_cast<void>(tiny.prepare(rate, kMaxFrames));
        for (const double c : tiny.coefficients())
            clamped = clamped && std::fabs(c) <= DifferentialSurround::max_abs_coefficient;
    }
    check(clamped, "Depth 1e-9: coefficients clamped to |c| <= 0.9999");

    // Impulse in the side channel: S = 1 at frame 0 (L = 1, R = -1).
    DifferentialSurround surround(make_config(1.0, 1.0));
    static_cast<void>(surround.prepare(kRate, kMaxFrames));
    Signal l(20000, 0.0F);
    Signal r(20000, 0.0F);
    l[0] = 1.0F;
    r[0] = -1.0F;
    static_cast<void>(run(surround, l, r));

    double energy = 0.0;
    bool mid_zero = true;
    for (std::size_t i = 0; i < l.size(); ++i) {
        const double side = 0.5 * (static_cast<double>(l[i]) - static_cast<double>(r[i]));
        energy += side * side;
        mid_zero = mid_zero && l[i] == -r[i];
    }
    std::printf("[INFO] Side impulse response energy (depth 1): %.9f\n", energy);
    check(std::fabs(energy - 1.0) < 1e-6 && mid_zero,
          "Cascade impulse response energy = 1 within 1e-6; mid stays zero");

    // Steady-state side gain at several frequencies (integer periods).
    bool gains_ok = true;
    for (const double f : {100.0, 1000.0, 5000.0, 15000.0}) {
        DifferentialSurround p(make_config(1.0, 1.0));
        static_cast<void>(p.prepare(kRate, kMaxFrames));
        constexpr std::size_t warmup = 20000;
        constexpr std::size_t window = 9600;
        Signal sl(warmup + window);
        Signal sr(warmup + window);
        for (std::size_t n = 0; n < sl.size(); ++n) {
            sl[n] = static_cast<float>(0.5 * std::sin(2.0 * kPi * f * static_cast<double>(n) / kRate));
            sr[n] = -sl[n];
        }
        static_cast<void>(run(p, sl, sr));

        double s = 0.0, c = 0.0;
        for (std::size_t n = warmup; n < sl.size(); ++n) {
            const double ph = 2.0 * kPi * f * static_cast<double>(n) / kRate;
            s += static_cast<double>(sl[n]) * std::sin(ph);
            c += static_cast<double>(sl[n]) * std::cos(ph);
        }
        const double amplitude = 2.0 * std::sqrt(s * s + c * c) / window;
        gains_ok = gains_ok && std::fabs(amplitude / 0.5 - 1.0) < 1e-4;
    }
    check(gains_ok, "Side-path sine gain = 1 within 1e-4 at 100 Hz .. 15 kHz");
}

void test_depth_controls_dispersion()
{
    bool monotonic = true;
    bool continuous = true;

    for (const double f : {250.0, 1000.0, 4000.0}) {
        double previous = 0.0;
        std::printf("[INFO] Side phase lag at %6.0f Hz:", f);
        for (const double depth : {0.001, 0.25, 0.5, 0.75, 1.0}) {
            DifferentialSurround p(make_config(1.0, depth));
            static_cast<void>(p.prepare(kRate, kMaxFrames));
            const double lag = -cascade_phase_unwrapped(p, f) * 180.0 / kPi;
            std::printf("  d=%.3f: %7.1f deg", depth, lag);

            if (depth == 0.001)
                continuous = continuous && lag < 5.0;
            else
                monotonic = monotonic && lag > previous;
            previous = lag;
        }
        std::printf("\n");
    }

    check(monotonic, "Phase dispersion increases strictly with depth (250 Hz/1 kHz/4 kHz)");
    check(continuous, "Depth 0.001 is near-identity (< 5 deg below 4 kHz)");
}

// Panned sine L = x, R = 0.5x: M = 0.75x, S = 0.25x. With side phase phi,
// zero-lag correlation = 0.5 / sqrt(0.625^2 - 0.375^2 cos^2 phi).
void test_sine_correlation_matches_theory()
{
    bool ok = true;
    for (const double depth : {0.25, 0.5, 1.0}) {
        for (const double f : {250.0, 1000.0, 4000.0}) {
            DifferentialSurround p(make_config(1.0, depth));
            static_cast<void>(p.prepare(kRate, kMaxFrames));

            constexpr std::size_t warmup = 20000;
            constexpr std::size_t window = 9600;
            Signal l(warmup + window);
            for (std::size_t n = 0; n < l.size(); ++n)
                l[n] = static_cast<float>(std::sin(2.0 * kPi * f * static_cast<double>(n) / kRate));
            Signal r = scaled(l, 0.5F);
            static_cast<void>(run(p, l, r));

            const double measured = stats(l, r, warmup).correlation;
            const double phi = cascade_phase(p, f);
            const double cos_phi = std::cos(phi);
            const double expected = 0.5 / std::sqrt(0.625 * 0.625 - 0.375 * 0.375 * cos_phi * cos_phi);

            if (f == 1000.0)
                std::printf("[INFO] Panned 1 kHz sine, depth %.2f: correlation %.4f "
                            "(theory %.4f, input 1.0000)\n", depth, measured, expected);

            ok = ok && std::fabs(measured - expected) < 1e-3;
        }
    }
    check(ok, "Panned-sine L/R correlation matches all-pass phase theory within 1e-3");
}

// Broadband panned white noise: zero-lag correlation depends on the
// cascade's first impulse-response sample h0 = prod(c_i):
//   corr = (m - s) / sqrt((m + s)^2 - 4 (sqrt(m s) h0)^2),  m = 0.5625, s = 0.0625.
void test_broadband_decorrelation()
{
    const Signal x = noise(192000, 15);
    const Signal in_r = scaled(x, 0.5F);
    const double m = 0.5625;
    const double s = 0.0625;

    // With h0 ~ 0 the correlation reaches its limit (m - s) / (m + s) = 0.8;
    // it is not a monotonic function of depth beyond that.
    const double limit = (m - s) / (m + s);

    bool ok = true;
    bool saturates = true;
    for (const double depth : {0.0, 0.05, 0.25, 1.0}) {
        DifferentialSurround p(make_config(1.0, depth));
        static_cast<void>(p.prepare(kRate, kMaxFrames));
        Signal l = x;
        Signal r = in_r;
        static_cast<void>(run(p, l, r));

        double h0 = 1.0;
        if (depth > 0.0)
            for (const double c : p.coefficients())
                h0 *= c;

        const double expected = (m - s) / std::sqrt((m + s) * (m + s) - 4.0 * m * s * h0 * h0);
        const double measured = stats(l, r, 4000).correlation;
        std::printf("[INFO] Panned white noise, depth %.2f: L/R correlation %.4f "
                    "(theory %.4f, h0 = %+.4f)\n", depth, measured, expected, h0);

        ok = ok && std::fabs(measured - expected) < 0.01;
        if (depth > 0.0)
            saturates = saturates && std::fabs(measured - limit) < 0.01;
    }
    check(ok, "Broadband correlation matches theory within 0.01");
    check(saturates,
          "Broadband correlation drops to the h0=0 limit 0.8 for depth >= 0.05 (not monotonic beyond)");

    // Independent mid and side: an all-pass on S cannot change correlation.
    const Signal y = noise(96000, 16);
    Signal il(y.size());
    Signal ir(y.size());
    for (std::size_t i = 0; i < y.size(); ++i) {
        il[i] = x[i] + 0.3F * y[i];
        ir[i] = x[i] - 0.3F * y[i];
    }
    DifferentialSurround p(make_config(1.0, 1.0));
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Signal l = il;
    Signal r = ir;
    static_cast<void>(run(p, l, r));

    const double before = stats(il, ir, 4000).correlation;
    const double after = stats(l, r, 4000).correlation;
    std::printf("[INFO] Independent M/S noise, depth 1: correlation %.4f -> %.4f "
                "(no change expected)\n", before, after);
    check(std::fabs(before - after) < 0.01,
          "Independent mid/side: correlation unchanged (honest limitation)");
}

// ------------------------------------------------------------------
// Symmetry, blocks, reset, robustness
// ------------------------------------------------------------------

void test_symmetry()
{
    const auto config = make_config(1.6, 0.8);
    const Signal a = noise(8000, 17);
    const Signal b = noise(8000, 18, 0.5F);

    DifferentialSurround p1(config);
    static_cast<void>(p1.prepare(kRate, kMaxFrames));
    Signal l1 = a;
    Signal r1 = b;
    static_cast<void>(run(p1, l1, r1));

    DifferentialSurround p2(config);
    static_cast<void>(p2.prepare(kRate, kMaxFrames));
    Signal l2 = b;
    Signal r2 = a;
    static_cast<void>(run(p2, l2, r2));

    check(l1 == r2 && r1 == l2, "Swapping L/R inputs swaps the outputs bit-exactly");
}

void test_blocks()
{
    const auto config = make_config(1.4, 0.6);
    const Signal in_l = noise(20000, 19);
    const Signal in_r = noise(20000, 20);

    DifferentialSurround whole(config);
    static_cast<void>(whole.prepare(kRate, kMaxFrames));
    Signal ref_l = in_l;
    Signal ref_r = in_r;
    static_cast<void>(run(whole, ref_l, ref_r, {512}));

    DifferentialSurround split(config);
    static_cast<void>(split.prepare(kRate, kMaxFrames));
    Signal l = in_l;
    Signal r = in_r;
    static_cast<void>(run(split, l, r, {1, 7, 512, 3, 100, 2, 255}));

    check(l == ref_l && r == ref_r,
          "Irregular block sizes bit-identical to 512-frame blocks");
}

void test_reset()
{
    const auto config = make_config(1.8, 1.0);

    DifferentialSurround fresh(config);
    static_cast<void>(fresh.prepare(kRate, kMaxFrames));
    const Signal probe_l = noise(3000, 21);
    const Signal probe_r = noise(3000, 22);
    Signal ref_l = probe_l;
    Signal ref_r = probe_r;
    static_cast<void>(run(fresh, ref_l, ref_r));

    DifferentialSurround p(config);
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Signal warm_l = noise(5000, 23);
    Signal warm_r = noise(5000, 24);
    static_cast<void>(run(p, warm_l, warm_r));

    Signal l = probe_l;
    Signal r = probe_r;
    static_cast<void>(run(p, l, r));
    check(l != ref_l, "Without reset, all-pass state carries over");

    p.reset();
    l = probe_l;
    r = probe_r;
    static_cast<void>(run(p, l, r));
    check(l == ref_l && r == ref_r,
          "After reset, output bit-identical to a freshly prepared processor");
}

void test_finite_output()
{
    const auto finite = [](const Signal& s) {
        return std::all_of(s.begin(), s.end(), [](float v) { return std::isfinite(v); });
    };

    bool ok = true;
    for (const double width : {0.0, 1.0, 2.0}) {
        for (const double depth : {0.0, 1.0}) {
            DifferentialSurround p(make_config(width, depth));
            static_cast<void>(p.prepare(kRate, kMaxFrames));

            Signal l = noise(5000, 25, 1.0e30F);
            Signal r = noise(5000, 26, 1.0e30F);
            for (std::size_t i = 0; i < 1000; ++i) {
                l[i] = (i % 2 == 0) ? std::numeric_limits<float>::max()
                                    : -std::numeric_limits<float>::max();
                r[i] = -l[i];
            }
            static_cast<void>(run(p, l, r));
            ok = ok && finite(l) && finite(r);
        }
    }
    check(ok, "Finite output for 1e30 noise and +/-FLT_MAX (saturated, never inf)");

    DifferentialSurround p(make_config(1.5, 1.0));
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Signal l = noise(3000, 27);
    Signal r = noise(3000, 28);
    l[100] = std::numeric_limits<float>::quiet_NaN();
    r[200] = std::numeric_limits<float>::infinity();
    static_cast<void>(run(p, l, r));
    check(finite(l) && finite(r),
          "Non-finite input sanitised when processing (no state poisoning)");
}

} // namespace

int main()
{
    test_configuration();
    test_acceptance();
    test_default_bypass();
    test_width_zero();
    test_width_unity_with_depth();
    test_width_enhancement();
    test_mono_input();
    test_tail_after_stereo();
    test_silence_tail_flushed();
    test_mono_sum_sweep();
    test_allpass_magnitude();
    test_depth_controls_dispersion();
    test_sine_correlation_matches_theory();
    test_broadband_decorrelation();
    test_symmetry();
    test_blocks();
    test_reset();
    test_finite_output();

    return ciayn::test::finish("CiAYN DifferentialSurround");
}
