// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/reverb_analysis.hpp>
#include <ciayn/dsp/stereo_reverb.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <numeric>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::ReverbConfig;
using ciayn::dsp::ReverbError;
using ciayn::dsp::StereoReverb;
using ciayn::test::check;

namespace dsp = ciayn::dsp;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 512;
constexpr double kPi = std::numbers::pi;

using Signal = std::vector<float>;

struct Stereo {
    Signal left;
    Signal right;
};

ReverbConfig wet_only(ReverbConfig config = {})
{
    config.wet = 1.0;
    config.dry = 0.0;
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

void run(StereoReverb& reverb, Stereo& io,
         std::initializer_list<std::uint32_t> block_sizes = {kMaxFrames},
         std::uint32_t rate = kRate)
{
    const std::vector<std::uint32_t> sizes(block_sizes);
    std::size_t offset = 0;
    std::size_t next = 0;
    while (offset < io.left.size()) {
        const auto remaining = static_cast<std::uint32_t>(io.left.size() - offset);
        const std::uint32_t frames = std::min(sizes[next % sizes.size()], remaining);
        ++next;
        const AudioBlock block{io.left.data() + offset, io.right.data() + offset,
                               frames, rate};
        if (!reverb.accepts(block))
            return;
        reverb.process(block);
        offset += frames;
    }
}

// Wet-only impulse response (unit impulse in the chosen input channels).
Stereo impulse_response(ReverbConfig config, double seconds,
                        bool left = true, bool right = true,
                        std::uint32_t rate = kRate)
{
    StereoReverb reverb(wet_only(config));
    static_cast<void>(reverb.prepare(rate, kMaxFrames));
    const auto length = static_cast<std::size_t>(seconds * static_cast<double>(rate));
    Stereo ir{Signal(length, 0.0F), Signal(length, 0.0F)};
    ir.left[0] = left ? 1.0F : 0.0F;
    ir.right[0] = right ? 1.0F : 0.0F;
    run(reverb, ir, {kMaxFrames}, rate);
    return ir;
}

double energy(const Signal& s, std::size_t begin = 0)
{
    double e = 0.0;
    for (std::size_t i = begin; i < s.size(); ++i)
        e += static_cast<double>(s[i]) * static_cast<double>(s[i]);
    return e;
}

double db(double ratio) { return 10.0 * std::log10(ratio); }

// RBJ constant-0-dB-peak band-pass, applied in double.
std::vector<double> band_pass(const Signal& x, double f0, double q, double fs = kRate)
{
    const double w = 2.0 * kPi * f0 / fs;
    const double alpha = std::sin(w) / (2.0 * q);
    const double a0 = 1.0 + alpha;
    const double b0 = alpha / a0;
    const double b2 = -alpha / a0;
    const double a1 = -2.0 * std::cos(w) / a0;
    const double a2 = (1.0 - alpha) / a0;

    std::vector<double> y(x.size());
    double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double in = x[i];
        const double out = b0 * in + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = in;
        y2 = y1;
        y1 = out;
        y[i] = out;
    }
    return y;
}

constexpr double kBandQ = 1.4;   // ~ one octave

// Estimated T60 of the stereo impulse response (broadband if band_hz == 0).
dsp::Rt60Estimate measure(const Stereo& ir, double band_hz = 0.0)
{
    std::vector<double> e(ir.left.size());
    if (band_hz > 0.0) {
        const auto l = band_pass(ir.left, band_hz, kBandQ);
        const auto r = band_pass(ir.right, band_hz, kBandQ);
        for (std::size_t i = 0; i < e.size(); ++i)
            e[i] = l[i] * l[i] + r[i] * r[i];
    } else {
        for (std::size_t i = 0; i < e.size(); ++i) {
            const double l = ir.left[i];
            const double r = ir.right[i];
            e[i] = l * l + r * r;
        }
    }
    return dsp::estimate_rt60(e, kRate);
}

// Designed decay time of line i at frequency f:
//   T_i(f) = T60 / (1 + log|L_i(f)| / log g_i).
double designed_t60(const StereoReverb& reverb, std::size_t i, double f, double fs = kRate)
{
    const double a = reverb.damping_coefficients()[i];
    const double g = reverb.feedback_gains()[i];
    const std::complex<double> z1 = std::polar(1.0, -2.0 * kPi * f / fs);
    const double mag = std::abs((1.0 - a) / (1.0 - a * z1));
    return reverb.config().decay_time_seconds / (1.0 + std::log(mag) / std::log(g));
}

// Designed range over all lines and over a band [f_lo, f_hi].
std::pair<double, double> designed_range(const StereoReverb& reverb, double f_lo, double f_hi)
{
    double lo = std::numeric_limits<double>::infinity();
    double hi = 0.0;
    for (std::size_t i = 0; i < StereoReverb::line_count; ++i) {
        for (const double f : {f_lo, f_hi}) {
            const double t = designed_t60(reverb, i, f);
            lo = std::min(lo, t);
            hi = std::max(hi, t);
        }
    }
    return {lo, hi};
}

bool all_finite(const Stereo& s)
{
    const auto finite = [](float v) { return std::isfinite(v); };
    return std::all_of(s.left.begin(), s.left.end(), finite)
        && std::all_of(s.right.begin(), s.right.end(), finite);
}

// ------------------------------------------------------------------
// Configuration
// ------------------------------------------------------------------

void test_configuration()
{
    const ReverbConfig d;
    check(d.room_size == 1.0 && d.decay_time_seconds == 2.0
              && d.damping_frequency_hz == 6000.0 && d.pre_delay_ms == 15.0
              && d.wet == 0.25 && d.dry == 1.0 && d.stereo_width == 1.0,
          "Defaults match the specification");

    struct Field {
        double ReverbConfig::*member;
        double below;
        double above;
        ReverbError error;
    };
    const Field fields[] = {
        {&ReverbConfig::room_size, 0.49, 2.01, ReverbError::room_size_invalid},
        {&ReverbConfig::decay_time_seconds, 0.19, 12.01, ReverbError::decay_invalid},
        {&ReverbConfig::damping_frequency_hz, 499.0, 20001.0, ReverbError::damping_invalid},
        {&ReverbConfig::pre_delay_ms, -0.01, 100.01, ReverbError::pre_delay_invalid},
        {&ReverbConfig::wet, -0.01, 1.01, ReverbError::wet_invalid},
        {&ReverbConfig::dry, -0.01, 2.01, ReverbError::dry_invalid},
        {&ReverbConfig::stereo_width, -0.01, 2.01, ReverbError::width_invalid},
    };

    bool rejected = true;
    for (const Field& f : fields) {
        for (const double v : {f.below, f.above, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()}) {
            ReverbConfig c;
            c.*f.member = v;
            rejected = rejected && dsp::validate_config(c) == f.error;
        }
    }
    check(rejected, "Every field rejects below/above range, NaN and +/-inf with its error");

    ReverbConfig limits;
    limits.room_size = 2.0;
    limits.decay_time_seconds = 12.0;
    limits.damping_frequency_hz = 500.0;
    limits.pre_delay_ms = 100.0;
    limits.wet = 1.0;
    limits.dry = 0.0;
    limits.stereo_width = 2.0;
    check(dsp::validate_config(limits) == ReverbError::none, "Range limits accepted");
    limits.dry = 2.0;
    check(dsp::validate_config(limits) == ReverbError::none, "Dry maximum 2.0 accepted (1.2)");

    StereoReverb reverb;
    ReverbConfig bad;
    bad.wet = 2.0;
    check(reverb.set_config(bad) == ReverbError::wet_invalid
              && reverb.config().wet == 0.25,
          "Invalid set_config keeps the stored configuration");

    StereoReverb invalid(bad);
    check(invalid.last_error() == ReverbError::wet_invalid
              && !invalid.prepare(kRate, kMaxFrames) && !invalid.is_prepared(),
          "Invalid configuration fails preparation");

    bool names = true;
    for (int e = 0; e <= static_cast<int>(ReverbError::memory_limit_exceeded); ++e)
        names = names && std::strcmp(dsp::to_string(static_cast<ReverbError>(e)), "unknown") != 0;
    check(names, "Every reverb error has a description");
}

void test_sample_rate_limits()
{
    StereoReverb reverb;
    check(!reverb.prepare(7999, kMaxFrames)
              && reverb.last_error() == ReverbError::sample_rate_invalid
              && !reverb.prepare(192001, kMaxFrames)
              && reverb.last_error() == ReverbError::sample_rate_invalid,
          "Sample rates below 8 kHz and above 192 kHz rejected");

    // Default damping 6 kHz needs fs > 13.33 kHz.
    check(!reverb.prepare(8000, kMaxFrames)
              && reverb.last_error() == ReverbError::damping_above_limit
              && reverb.prepare(16000, kMaxFrames),
          "Damping >= 0.45 fs rejected (default fails at 8 kHz, passes at 16 kHz)");

    ReverbConfig hf;
    hf.damping_frequency_hz = 20000.0;
    StereoReverb high(hf);
    check(!high.prepare(44100, kMaxFrames)
              && high.last_error() == ReverbError::damping_above_limit
              && high.prepare(48000, kMaxFrames),
          "Damping 20 kHz rejected at 44.1 kHz, accepted at 48 kHz");

    ReverbConfig low;
    low.damping_frequency_hz = 3000.0;
    StereoReverb low_rate(low);
    check(low_rate.prepare(8000, kMaxFrames) && low_rate.prepare(192000, kMaxFrames),
          "8 kHz and 192 kHz supported");

    check(reverb.prepare(kRate, kMaxFrames), "Default configuration prepares at 48 kHz");

    Signal l(kMaxFrames + 1);
    Signal r(kMaxFrames + 1);
    check(reverb.accepts({l.data(), r.data(), kMaxFrames, kRate})
              && !reverb.accepts({l.data(), r.data(), kMaxFrames, 44100})
              && !reverb.accepts({l.data(), r.data(), kMaxFrames + 1, kRate}),
          "accepts() rejects wrong sample rate and excessive block size");
}

void test_memory_bounds()
{
    ReverbConfig worst;
    worst.room_size = 2.0;
    worst.pre_delay_ms = 100.0;
    StereoReverb reverb(worst);
    const bool ok = reverb.prepare(192000, kMaxFrames);

    const auto& m = reverb.delay_lengths();
    const std::size_t lines = std::accumulate(m.begin(), m.end(), std::size_t{0});
    std::uint32_t max_tap = 0;
    for (std::size_t k = 0; k < StereoReverb::tap_count; ++k)
        max_tap = std::max({max_tap, reverb.left_tap_delays()[k], reverb.right_tap_delays()[k]});
    const std::size_t ring = std::size_t{reverb.pre_delay_samples()} + max_tap + 1U;
    const std::size_t expected = (lines + 2U * ring) * sizeof(float);

    std::printf("[INFO] Worst-case memory (192 kHz, room 2, pre-delay 100 ms): "
                "%zu bytes (%.3f MiB); FDN %zu samples, ring %zu frames\n",
                reverb.memory_bytes(), static_cast<double>(reverb.memory_bytes()) / 1048576.0,
                lines, ring);

    check(ok && reverb.memory_bytes() == expected,
          "memory_bytes() matches (sum m_i + 2 (P + D_max + 1)) * 4");
    check(reverb.memory_bytes() <= StereoReverb::max_memory_bytes,
          "Worst valid configuration stays within the 4 MiB bound");
}

// ------------------------------------------------------------------
// Design properties
// ------------------------------------------------------------------

void test_delay_design()
{
    bool primes = true;
    bool coprime = true;
    bool increasing = true;
    for (const std::uint32_t rate : {8000U, 44100U, 48000U, 192000U}) {
        for (const double room : {0.5, 1.0, 2.0}) {
            ReverbConfig c;
            c.room_size = room;
            c.damping_frequency_hz = 3000.0;
            StereoReverb reverb(c);
            static_cast<void>(reverb.prepare(rate, kMaxFrames));
            const auto& m = reverb.delay_lengths();
            for (std::size_t i = 0; i < m.size(); ++i) {
                for (std::uint32_t d = 2; d * d <= m[i]; ++d)
                    primes = primes && m[i] % d != 0U;
                if (i > 0)
                    increasing = increasing && m[i] > m[i - 1];
                for (std::size_t j = 0; j < i; ++j)
                    coprime = coprime && std::gcd(m[i], m[j]) == 1U;
            }
        }
    }
    check(primes && increasing && coprime,
          "FDN delays are distinct increasing primes, pairwise coprime (12 configs)");

    // Feedback gains: g_i = 10^(-3 m_i / (fs T60)), all < 1.
    bool gains = true;
    bool damping = true;
    for (const double t60 : {0.2, 2.0, 12.0}) {
        for (const double fd : {500.0, 6000.0, 20000.0}) {
            ReverbConfig c;
            c.decay_time_seconds = t60;
            c.damping_frequency_hz = fd;
            StereoReverb reverb(c);
            static_cast<void>(reverb.prepare(kRate, kMaxFrames));
            for (std::size_t i = 0; i < StereoReverb::line_count; ++i) {
                const double m = reverb.delay_lengths()[i];
                const double g = reverb.feedback_gains()[i];
                const double a = reverb.damping_coefficients()[i];
                gains = gains && g < 1.0
                    && std::fabs(g - std::pow(10.0, -3.0 * m / (kRate * t60))) < 1e-15;
                damping = damping && a >= 0.0 && a < 1.0
                    && std::fabs(designed_t60(reverb, i, fd) / t60 - 0.5) < 1e-9
                    && std::fabs(designed_t60(reverb, i, 0.0) / t60 - 1.0) < 1e-12;
            }
        }
    }
    check(gains, "Feedback gains g_i = 10^(-3 m_i / (fs T60)) < 1");
    check(damping, "Damping design: a_i in [0,1), designed T(0) = T60, T(f_d) = T60/2");

    ReverbConfig worst;
    worst.room_size = 0.5;
    worst.decay_time_seconds = 12.0;
    worst.damping_frequency_hz = 20000.0;
    double g_max = 0.0;
    for (const std::uint32_t rate : {48000U, 96000U, 192000U}) {
        StereoReverb reverb(worst);
        static_cast<void>(reverb.prepare(rate, kMaxFrames));
        for (const double g : reverb.feedback_gains())
            g_max = std::max(g_max, g);
    }
    std::printf("[INFO] Largest feedback gain over valid configurations: %.5f\n", g_max);
    check(g_max < 0.9916, "Worst-case loop gain bound max g_i < 0.9916 (stable margin)");
}

// ------------------------------------------------------------------
// Bypass, mixing, impulse response
// ------------------------------------------------------------------

void test_dry_bypass()
{
    ReverbConfig c;
    c.wet = 0.0;
    c.dry = 1.0;
    StereoReverb reverb(c);
    static_cast<void>(reverb.prepare(kRate, kMaxFrames));

    Stereo in{noise(5000, 1), noise(5000, 2)};
    in.left[10] = std::numeric_limits<float>::quiet_NaN();
    Stereo io = in;
    run(reverb, io);

    check(reverb.is_bypassed() && reverb.latency_samples() == 0,
          "wet 0, dry 1: exact bypass with zero latency");
    check(std::memcmp(io.left.data(), in.left.data(), in.left.size() * sizeof(float)) == 0
              && std::memcmp(io.right.data(), in.right.data(), in.right.size() * sizeof(float)) == 0,
          "Exact dry bypass is bit-identical (buffers untouched)");

    c.dry = 0.5;
    StereoReverb half(c);
    static_cast<void>(half.prepare(kRate, kMaxFrames));
    Stereo h{noise(5000, 1), noise(5000, 2)};
    run(half, h);
    bool exact = !half.is_bypassed();
    const Signal ref_l = noise(5000, 1);
    for (std::size_t i = 0; i < h.left.size(); ++i)
        exact = exact && h.left[i] == 0.5F * ref_l[i];
    check(exact, "wet 0, dry 0.5: output is exactly 0.5 x");
}

void test_wet_only_and_onset()
{
    bool silent_before = true;
    bool onset_ok = true;
    for (const double pre : {0.0, 15.0, 100.0}) {
        ReverbConfig c;
        c.pre_delay_ms = pre;
        StereoReverb probe(wet_only(c));
        static_cast<void>(probe.prepare(kRate, kMaxFrames));
        const std::uint32_t expected = probe.pre_delay_samples()
            + std::min(probe.left_tap_delays()[0], probe.right_tap_delays()[0]);

        const Stereo ir = impulse_response(c, 0.5);
        std::size_t onset = ir.left.size();
        for (std::size_t i = 0; i < ir.left.size() && onset == ir.left.size(); ++i)
            if (ir.left[i] != 0.0F || ir.right[i] != 0.0F)
                onset = i;

        std::printf("[INFO] Pre-delay %5.1f ms: P = %u frames, first wet sample at frame %zu "
                    "(expected %u)\n", pre, probe.pre_delay_samples(), onset, expected);

        silent_before = silent_before && ir.left[0] == 0.0F && ir.right[0] == 0.0F;
        onset_ok = onset_ok
            && probe.pre_delay_samples() == static_cast<std::uint32_t>(std::lround(pre * 48.0))
            && onset == expected;
    }
    check(silent_before, "Wet-only output has no direct sound");
    check(onset_ok, "First wet sample at pre-delay + first reflection (0/15/100 ms)");

    const Stereo ir = impulse_response({}, 4.0);
    const double early = energy(ir.left) + energy(ir.right);
    double tail = 0.0;
    for (std::size_t i = kRate; i < static_cast<std::size_t>(1.1 * kRate); ++i)
        tail += static_cast<double>(ir.left[i]) * static_cast<double>(ir.left[i])
              + static_cast<double>(ir.right[i]) * static_cast<double>(ir.right[i]);
    std::printf("[INFO] Default IR energy %.4f; energy in 1.0 .. 1.1 s: %.3e\n", early, tail);
    check(tail > 0.0, "Impulse response has a nonzero reverberation tail after 1 s");
}

void test_tail_flushed()
{
    ReverbConfig c;
    c.decay_time_seconds = 0.2;
    const Stereo ir = impulse_response(c, 4.0);

    std::size_t last_nonzero = 0;
    std::size_t subnormal = 0;
    for (std::size_t i = 0; i < ir.left.size(); ++i) {
        for (const float v : {ir.left[i], ir.right[i]}) {
            if (v != 0.0F)
                last_nonzero = i;
            if (std::fpclassify(v) == FP_SUBNORMAL)
                ++subnormal;
        }
    }
    std::printf("[INFO] T60 0.2 s: last nonzero wet sample at %.3f s, subnormal outputs %zu\n",
                static_cast<double>(last_nonzero) / kRate, subnormal);
    check(last_nonzero < 3U * kRate && subnormal == 0,
          "Tail reaches exact zero (flush) with no subnormal output");
}

void test_wet_dry_mix()
{
    const Stereo in{noise(20000, 3), noise(20000, 4)};

    StereoReverb wet_proc(wet_only());
    static_cast<void>(wet_proc.prepare(kRate, kMaxFrames));
    Stereo wet = in;
    run(wet_proc, wet);

    ReverbConfig c;
    c.wet = 0.3;
    c.dry = 0.7;
    StereoReverb mix_proc(c);
    static_cast<void>(mix_proc.prepare(kRate, kMaxFrames));
    Stereo mix = in;
    run(mix_proc, mix);

    bool ok = true;
    for (std::size_t i = 0; i < in.left.size(); ++i) {
        for (const auto& [y, x, w] : {std::tuple{mix.left[i], in.left[i], wet.left[i]},
                                      std::tuple{mix.right[i], in.right[i], wet.right[i]}}) {
            const double expected = 0.7 * static_cast<double>(x) + 0.3 * static_cast<double>(w);
            const double bound = 1.2e-7 * (std::fabs(static_cast<double>(x)) + std::fabs(static_cast<double>(w))) + 1e-30;
            ok = ok && std::fabs(static_cast<double>(y) - expected) <= bound;
        }
    }
    check(ok, "Mix = dry * x + wet * (wet-only output) within float rounding");
}

// ------------------------------------------------------------------
// Decay and damping
// ------------------------------------------------------------------

void test_estimator()
{
    bool ok = true;
    for (const double t60 : {0.3, 2.0, 7.0}) {
        const auto n = static_cast<std::size_t>(3.0 * t60 * kRate);
        std::vector<double> e(n);
        for (std::size_t i = 0; i < n; ++i)
            e[i] = std::pow(10.0, -6.0 * static_cast<double>(i) / (kRate * t60));
        const auto est = dsp::estimate_rt60(e, kRate);
        ok = ok && est.valid && std::fabs(est.t60_seconds / t60 - 1.0) < 1e-6
            && est.r_squared > 0.999999;
    }
    check(ok, "Estimator recovers synthetic exponential decays (rel. error < 1e-6)");

    const std::vector<double> zeros(1000, 0.0);
    std::vector<double> flat(1000, 1.0);
    check(!dsp::estimate_rt60(zeros, kRate).valid && !dsp::estimate_rt60(flat, kRate).valid,
          "Estimator reports invalid for silent or insufficiently decaying input");
}

void test_rt60_accuracy()
{
    bool band_ok = true;
    bool broad_ok = true;
    for (const double t60 : {0.5, 2.0, 5.0}) {
        ReverbConfig c;
        c.decay_time_seconds = t60;
        c.damping_frequency_hz = 20000.0;
        StereoReverb design(c);
        static_cast<void>(design.prepare(kRate, kMaxFrames));
        const Stereo ir = impulse_response(c, 2.0 * t60 + 0.5);

        const auto broad = measure(ir);
        const auto low = measure(ir, 250.0);
        const auto mid = measure(ir, 1000.0);
        const auto [low_lo, low_hi] = designed_range(design, 250.0 / std::numbers::sqrt2,
                                                     250.0 * std::numbers::sqrt2);
        const auto [mid_lo, mid_hi] = designed_range(design, 1000.0 / std::numbers::sqrt2,
                                                     1000.0 * std::numbers::sqrt2);

        std::printf("[INFO] RT60 %.1f s (damping 20 kHz): broadband T30 %.3f s (r2 %.5f), "
                    "250 Hz %.3f s [design %.3f..%.3f], 1 kHz %.3f s [design %.3f..%.3f]\n",
                    t60, broad.t60_seconds, broad.r_squared, low.t60_seconds, low_lo, low_hi,
                    mid.t60_seconds, mid_lo, mid_hi);

        band_ok = band_ok && low.valid && mid.valid
            && low.t60_seconds > 0.95 * low_lo && low.t60_seconds < 1.05 * low_hi
            && mid.t60_seconds > 0.95 * mid_lo && mid.t60_seconds < 1.05 * mid_hi;

        // Broadband T30 mixes all bands; high bands decay faster, so it is
        // below the DC design value. Documented, not hidden.
        broad_ok = broad_ok && broad.valid && broad.t60_seconds > 0.7 * t60
            && broad.t60_seconds <= 1.0 * t60;
    }
    check(band_ok, "250 Hz and 1 kHz band T30 within 5% of the designed decay (0.5/2/5 s)");
    check(broad_ok, "Broadband T30 between 0.7 and 1.0 x RT60 (frequency-weighted mixture)");
}

void test_damping()
{
    ReverbConfig c;   // T60 2 s, damping 6 kHz
    StereoReverb design(c);
    static_cast<void>(design.prepare(kRate, kMaxFrames));
    const Stereo ir = impulse_response(c, 4.5);

    const auto low = measure(ir, 250.0);
    const auto high = measure(ir, 8000.0);
    const auto [hi_lo, hi_hi] = designed_range(design, 8000.0 / std::numbers::sqrt2,
                                               8000.0 * std::numbers::sqrt2);
    std::printf("[INFO] Damping 6 kHz, RT60 2 s: 250 Hz T30 %.3f s, 8 kHz T30 %.3f s "
                "[design %.3f..%.3f]\n", low.t60_seconds, high.t60_seconds, hi_lo, hi_hi);

    check(high.valid && low.valid && high.t60_seconds < 0.75 * low.t60_seconds,
          "High frequencies decay faster than low frequencies (8 kHz < 0.75 x 250 Hz)");
    check(high.t60_seconds > 0.85 * hi_lo && high.t60_seconds < 1.15 * hi_hi,
          "8 kHz band T30 within 15% of the designed band range");

    double previous = 0.0;
    bool ordered = true;
    for (const double fd : {2000.0, 6000.0, 20000.0}) {
        ReverbConfig d;
        d.damping_frequency_hz = fd;
        const auto t = measure(impulse_response(d, 4.5), 8000.0).t60_seconds;
        std::printf("[INFO] Damping %5.0f Hz: 8 kHz band T30 %.3f s\n", fd, t);
        ordered = ordered && t > previous;
        previous = t;
    }
    check(ordered, "Higher damping frequency gives longer HF decay (2k < 6k < 20k)");
}

void test_room_size()
{
    std::array<double, 3> first{};
    std::array<double, 3> total{};
    std::array<double, 3> t250{};
    const double rooms[] = {0.5, 1.0, 2.0};
    for (std::size_t r = 0; r < 3; ++r) {
        ReverbConfig c;
        c.room_size = rooms[r];
        c.pre_delay_ms = 0.0;
        StereoReverb reverb(c);
        static_cast<void>(reverb.prepare(kRate, kMaxFrames));
        first[r] = reverb.left_tap_delays()[0];
        const auto& m = reverb.delay_lengths();
        total[r] = static_cast<double>(std::accumulate(m.begin(), m.end(), 0U));
        t250[r] = measure(impulse_response(c, 4.5), 250.0).t60_seconds;
        std::printf("[INFO] Room %.1f: first reflection %.0f frames, sum m_i %.0f "
                    "(mode density %.3f modes/Hz), 250 Hz T30 %.3f s\n",
                    rooms[r], first[r], total[r], total[r] / kRate, t250[r]);
    }
    check(first[0] < first[1] && first[1] < first[2]
              && std::fabs(first[2] / first[1] - 2.0) < 0.02,
          "Larger room: later first reflection (scales with room size)");
    check(std::fabs(total[2] / total[1] - 2.0) < 0.01 && std::fabs(total[0] / total[1] - 0.5) < 0.01,
          "FDN delay sum (mode density) scales with room size");
    check(std::fabs(t250[0] / t250[1] - 1.0) < 0.05 && std::fabs(t250[2] / t250[1] - 1.0) < 0.05,
          "Room size does not change the decay time (within 5%)");
}

// ------------------------------------------------------------------
// Stereo behaviour
// ------------------------------------------------------------------

double correlation(const Stereo& s, std::size_t begin)
{
    double ll = 0.0, rr = 0.0, lr = 0.0;
    for (std::size_t i = begin; i < s.left.size(); ++i) {
        const double l = s.left[i];
        const double r = s.right[i];
        ll += l * l;
        rr += r * r;
        lr += l * r;
    }
    return lr / std::sqrt(ll * rr);
}

void test_stereo()
{
    const Signal x = noise(6U * kRate, 5);
    const Signal y = noise(6U * kRate, 6);

    StereoReverb mono_proc(wet_only());
    static_cast<void>(mono_proc.prepare(kRate, kMaxFrames));
    Stereo mono{x, x};
    run(mono_proc, mono);

    StereoReverb stereo_proc(wet_only());
    static_cast<void>(stereo_proc.prepare(kRate, kMaxFrames));
    Stereo stereo{x, y};
    run(stereo_proc, stereo);

    const double rho_mono = correlation(mono, kRate);
    const double rho_stereo = correlation(stereo, kRate);
    const double balance = db(energy(mono.left, kRate) / energy(mono.right, kRate));
    std::printf("[INFO] Wet L/R correlation: mono noise %.4f, independent stereo noise %.4f "
                "(input 1.0 / ~0.0); mono-input L/R balance %.3f dB\n",
                rho_mono, rho_stereo, balance);

    check(std::fabs(rho_mono) < 0.2, "Mono input: wet L/R correlation |rho| < 0.2");
    check(std::fabs(rho_stereo) < 0.2, "Stereo input: wet L/R correlation |rho| < 0.2");
    check(std::fabs(balance) < 1.0, "Mono input: wet L/R energy balanced within 1 dB");

    ReverbConfig narrow = wet_only();
    narrow.stereo_width = 0.0;
    StereoReverb narrow_proc(narrow);
    static_cast<void>(narrow_proc.prepare(kRate, kMaxFrames));
    Stereo n{noise(20000, 7), noise(20000, 8)};
    run(narrow_proc, n);
    check(n.left == n.right, "Stereo width 0: wet output is exactly mono");

    ReverbConfig wide = wet_only();
    wide.stereo_width = 2.0;
    StereoReverb wide_proc(wide);
    static_cast<void>(wide_proc.prepare(kRate, kMaxFrames));
    Stereo w{x, x};
    run(wide_proc, w);
    std::printf("[INFO] Stereo width 2, mono noise: wet L/R correlation %.4f\n",
                correlation(w, kRate));
    check(correlation(w, kRate) < rho_mono, "Stereo width 2 lowers wet L/R correlation");
}

void test_symmetry()
{
    const Stereo from_left = impulse_response({}, 5.0, true, false);
    const Stereo from_right = impulse_response({}, 5.0, false, true);

    const double ll = energy(from_left.left);
    const double lr = energy(from_left.right);
    const double rl = energy(from_right.left);
    const double rr = energy(from_right.right);
    const double total_diff = db((ll + lr) / (rl + rr));
    const double balance_l = db(ll / lr);
    const double balance_r = db(rr / rl);

    std::printf("[INFO] Impulse in L: L %.4f R %.4f (%.2f dB); impulse in R: L %.4f R %.4f "
                "(%.2f dB); total difference %.3f dB\n",
                ll, lr, balance_l, rl, rr, balance_r, total_diff);

    check(std::fabs(total_diff) < 0.5, "L vs R impulse: total wet energy equal within 0.5 dB");
    check(balance_l > 0.0 && balance_r > 0.0 && std::fabs(balance_l - balance_r) < 0.5,
          "L vs R impulse: mirrored balance (same-side louder, within 0.5 dB)");
}

// ------------------------------------------------------------------
// Blocks, reset, robustness
// ------------------------------------------------------------------

void test_blocks_and_reset()
{
    const Stereo in{noise(30000, 9), noise(30000, 10)};
    ReverbConfig c;
    c.wet = 0.6;
    c.stereo_width = 1.3;

    StereoReverb whole(c);
    static_cast<void>(whole.prepare(kRate, kMaxFrames));
    Stereo ref = in;
    run(whole, ref, {512});

    StereoReverb split(c);
    static_cast<void>(split.prepare(kRate, kMaxFrames));
    Stereo io = in;
    run(split, io, {1, 7, 512, 3, 100, 2, 255, 64});
    check(io.left == ref.left && io.right == ref.right,
          "Irregular block sizes bit-identical to 512-frame blocks");

    // Reuse `split` (warm state): without reset the output differs.
    Stereo again = in;
    run(split, again);
    check(again.left != ref.left, "Without reset, reverb state carries over");

    split.reset();
    Stereo after = in;
    run(split, after);
    check(after.left == ref.left && after.right == ref.right,
          "After reset, output bit-identical to a freshly prepared processor");
}

void test_non_finite_input()
{
    Stereo clean{noise(20000, 11), noise(20000, 12)};
    Stereo dirty = clean;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (const std::size_t i : {std::size_t{5}, std::size_t{700}, std::size_t{9000}}) {
        dirty.left[i] = nan;
        dirty.right[i + 1] = inf;
        dirty.left[i + 2] = -inf;
        clean.left[i] = 0.0F;
        clean.right[i + 1] = 0.0F;
        clean.left[i + 2] = 0.0F;
    }

    ReverbConfig c;
    c.wet = 0.5;
    StereoReverb a(c);
    StereoReverb b(c);
    static_cast<void>(a.prepare(kRate, kMaxFrames));
    static_cast<void>(b.prepare(kRate, kMaxFrames));
    run(a, dirty);
    run(b, clean);

    check(all_finite(dirty), "NaN/inf input gives finite output");
    check(dirty.left == clean.left && dirty.right == clean.right,
          "Non-finite samples processed exactly as zeros (no state poisoning)");
}

void test_extreme_input()
{
    ReverbConfig c;
    c.room_size = 0.5;
    c.decay_time_seconds = 12.0;
    c.damping_frequency_hz = 20000.0;
    c.wet = 1.0;
    c.stereo_width = 2.0;
    StereoReverb reverb(c);
    static_cast<void>(reverb.prepare(kRate, kMaxFrames));

    Stereo io{noise(48000, 13, 1.0e30F), noise(48000, 14, 1.0e30F)};
    for (std::size_t i = 0; i < 2000; ++i) {
        io.left[i] = (i % 3 == 0) ? std::numeric_limits<float>::max()
                                  : -std::numeric_limits<float>::max();
        io.right[i] = io.left[i];
    }
    run(reverb, io);
    check(all_finite(io), "Finite output for +/-FLT_MAX and 1e30 noise (saturated)");
}

void test_long_run_stability()
{
    // Largest loop gain: room 0.5, T60 12 s, least damping.
    ReverbConfig c = wet_only();
    c.room_size = 0.5;
    c.decay_time_seconds = 12.0;
    c.damping_frequency_hz = 20000.0;
    StereoReverb reverb(c);
    static_cast<void>(reverb.prepare(kRate, kMaxFrames));

    constexpr std::size_t seconds_in = 60;
    constexpr std::size_t seconds_out = 20;
    Stereo io{noise(seconds_in * kRate, 15), noise(seconds_in * kRate, 16)};
    io.left.resize((seconds_in + seconds_out) * kRate, 0.0F);
    io.right.resize((seconds_in + seconds_out) * kRate, 0.0F);
    run(reverb, io);

    float peak = 0.0F;
    for (std::size_t i = 0; i < io.left.size(); ++i)
        peak = std::max({peak, std::fabs(io.left[i]), std::fabs(io.right[i])});

    std::vector<double> per_second;
    for (std::size_t s = 0; s < seconds_in + seconds_out; ++s) {
        double e = 0.0;
        for (std::size_t i = s * kRate; i < (s + 1) * kRate; ++i)
            e += static_cast<double>(io.left[i]) * static_cast<double>(io.left[i])
               + static_cast<double>(io.right[i]) * static_cast<double>(io.right[i]);
        per_second.push_back(e);
    }

    // Steady state: last 20 s of input vs seconds 20..40.
    double early = 0.0, late = 0.0;
    for (std::size_t s = 20; s < 40; ++s)
        early += per_second[s];
    for (std::size_t s = 40; s < 60; ++s)
        late += per_second[s];

    bool decreasing = true;
    for (std::size_t s = seconds_in + 1; s < seconds_in + seconds_out; ++s)
        decreasing = decreasing && per_second[s] < per_second[s - 1];

    const double rate_db = db(per_second[seconds_in + 15] / per_second[seconds_in + 5]) / 10.0;
    std::printf("[INFO] 60 s noise at T60 12 s, room 0.5: peak %.3f, energy 40-60 s / 20-40 s "
                "%.3f dB, free decay %.2f dB/s (design %.2f dB/s at DC)\n",
                static_cast<double>(peak), db(late / early), rate_db, -60.0 / 12.0);

    check(all_finite(io) && peak < 50.0F && std::fabs(db(late / early)) < 0.5,
          "Long run at the largest loop gain stays bounded (no energy growth)");
    check(decreasing, "After input stops, energy decreases every second (20 s)");
}

} // namespace

int main()
{
    test_configuration();
    test_sample_rate_limits();
    test_memory_bounds();
    test_delay_design();
    test_dry_bypass();
    test_wet_only_and_onset();
    test_tail_flushed();
    test_wet_dry_mix();
    test_estimator();
    test_rt60_accuracy();
    test_damping();
    test_room_size();
    test_stereo();
    test_symmetry();
    test_blocks_and_reset();
    test_non_finite_input();
    test_extreme_input();
    test_long_run_stability();

    return ciayn::test::finish("CiAYN StereoReverb");
}
