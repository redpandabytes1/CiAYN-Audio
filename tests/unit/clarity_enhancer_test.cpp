// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/clarity_enhancer.hpp>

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
#include <vector>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::ClarityConfig;
using ciayn::dsp::ClarityEnhancer;
using ciayn::dsp::ClarityError;
using ciayn::test::check;

namespace dsp = ciayn::dsp;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 480;
constexpr double kPi = std::numbers::pi;

using Signal = std::vector<float>;

struct Stereo {
    Signal left;
    Signal right;
};

ClarityConfig active(double intensity = 1.0)
{
    ClarityConfig c;
    c.intensity = intensity;
    return c;
}

// ------------------------------------------------------------------
// Deterministic signals
// ------------------------------------------------------------------

Signal white(std::size_t n, std::uint32_t seed, float amplitude = 1.0F)
{
    Signal s(n);
    std::uint32_t state = seed;
    for (float& v : s) {
        state = state * 1664525U + 1013904223U;
        v = amplitude * (static_cast<float>(state >> 8) / 8388608.0F - 1.0F);
    }
    return s;
}

// Low-passed (one pole, ~460 Hz): low-mid heavy, "dull".
Signal dull(std::size_t n, std::uint32_t seed)
{
    const Signal w = white(n, seed);
    Signal s(n);
    double y = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        y += 0.06 * (static_cast<double>(w[i]) - y);
        s[i] = static_cast<float>(3.0 * y);
    }
    return s;
}

// Approximately -3 dB/octave (Kellet economy pink filter).
Signal pink(std::size_t n, std::uint32_t seed)
{
    const Signal w = white(n, seed);
    Signal s(n);
    double b0 = 0.0, b1 = 0.0, b2 = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double x = w[i];
        b0 = 0.99765 * b0 + x * 0.0990460;
        b1 = 0.96300 * b1 + x * 0.2965164;
        b2 = 0.57000 * b2 + x * 1.0526913;
        s[i] = static_cast<float>(0.25 * (b0 + b1 + b2 + x * 0.1848));
    }
    return s;
}

// First difference of white noise (+6 dB/octave): "bright".
Signal bright(std::size_t n, std::uint32_t seed)
{
    const Signal w = white(n, seed);
    Signal s(n);
    float previous = 0.0F;
    for (std::size_t i = 0; i < n; ++i) {
        s[i] = 0.5F * (w[i] - previous);
        previous = w[i];
    }
    return s;
}

double sine(double amplitude, double f, std::size_t n)
{
    return amplitude * std::sin(2.0 * kPi * f * static_cast<double>(n) / kRate);
}

void run(ClarityEnhancer& p, Stereo& io,
         std::initializer_list<std::uint32_t> sizes_list = {kMaxFrames},
         std::uint32_t rate = kRate)
{
    const std::vector<std::uint32_t> sizes(sizes_list);
    std::size_t offset = 0;
    std::size_t next = 0;
    while (offset < io.left.size()) {
        const auto remaining = static_cast<std::uint32_t>(io.left.size() - offset);
        const std::uint32_t frames = std::min(sizes[next % sizes.size()], remaining);
        ++next;
        const AudioBlock block{io.left.data() + offset, io.right.data() + offset, frames, rate};
        if (!p.accepts(block))
            return;
        p.process(block);
        offset += frames;
    }
}

// Amplitude of the f component over [from, end) (integer periods).
double lockin(const Signal& y, double f, std::size_t from)
{
    double s = 0.0, c = 0.0;
    for (std::size_t n = from; n < y.size(); ++n) {
        const double ph = 2.0 * kPi * f * static_cast<double>(n) / kRate;
        s += static_cast<double>(y[n]) * std::sin(ph);
        c += static_cast<double>(y[n]) * std::cos(ph);
    }
    return 2.0 * std::sqrt(s * s + c * c) / static_cast<double>(y.size() - from);
}

double db(double ratio) { return 20.0 * std::log10(ratio); }

std::complex<double> band_response(const ClarityEnhancer::BandPass& b, double f,
                                   double fs = kRate)
{
    const std::complex<double> z1 = std::polar(1.0, -2.0 * kPi * f / fs);
    return b.b0 * (1.0 - z1 * z1) / (1.0 + b.a1 * z1 + b.a2 * z1 * z1);
}

// Static response for the given gains.
double static_gain(const ClarityEnhancer& p, double f, double gp, double gd, double fs = kRate)
{
    const auto& bands = p.bands();
    return std::abs(1.0 + gp * band_response(bands[ClarityEnhancer::presence_band], f, fs)
                    + gd * band_response(bands[ClarityEnhancer::detail_band], f, fs));
}

// Measures the 3 kHz probe gain (dB) in a given context signal.
double probe_gain_db(const ClarityConfig& config, const Signal& context, double probe_hz,
                     ClarityEnhancer* out = nullptr)
{
    Stereo io{Signal(context.size()), Signal(context.size())};
    for (std::size_t i = 0; i < context.size(); ++i)
        io.left[i] = static_cast<float>(sine(0.01, probe_hz, i) + static_cast<double>(context[i]));
    io.right = io.left;
    const Signal input = io.left;

    ClarityEnhancer local(config);
    ClarityEnhancer& p = out != nullptr ? *out : local;
    static_cast<void>(p.set_config(config));
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    run(p, io);
    return db(lockin(io.left, probe_hz, kRate) / lockin(input, probe_hz, kRate));
}

// ------------------------------------------------------------------
// Configuration and sample rates
// ------------------------------------------------------------------

void test_configuration()
{
    const ClarityConfig d;
    check(d.intensity == 0.0 && d.presence_boost_db == 3.0 && d.detail_boost_db == 1.5
              && d.masking_sensitivity == 0.5 && d.attack_ms == 10.0 && d.release_ms == 150.0,
          "Defaults match the specification");

    struct Field {
        double ClarityConfig::*member;
        double below;
        double above;
        ClarityError error;
    };
    const Field fields[] = {
        {&ClarityConfig::intensity, -0.01, 1.01, ClarityError::intensity_invalid},
        {&ClarityConfig::presence_boost_db, -0.01, 6.01, ClarityError::presence_invalid},
        {&ClarityConfig::detail_boost_db, -0.01, 4.01, ClarityError::detail_invalid},
        {&ClarityConfig::masking_sensitivity, -0.01, 1.01, ClarityError::sensitivity_invalid},
        {&ClarityConfig::attack_ms, 0.99, 100.01, ClarityError::attack_invalid},
        {&ClarityConfig::release_ms, 19.99, 1000.01, ClarityError::release_invalid},
    };
    bool rejected = true;
    for (const Field& f : fields) {
        for (const double v : {f.below, f.above, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()}) {
            ClarityConfig c;
            c.*f.member = v;
            rejected = rejected && dsp::validate_config(c) == f.error;
        }
    }
    check(rejected, "Every field rejects below/above range, NaN and +/-inf with its error");

    ClarityConfig limits;
    limits.intensity = 1.0;
    limits.presence_boost_db = 6.0;
    limits.detail_boost_db = 4.0;
    limits.masking_sensitivity = 1.0;
    limits.attack_ms = 1.0;
    limits.release_ms = 1000.0;
    check(dsp::validate_config(limits) == ClarityError::none, "Range limits accepted");

    ClarityEnhancer p;
    ClarityConfig bad;
    bad.attack_ms = 0.0;
    check(p.set_config(bad) == ClarityError::attack_invalid && p.config().attack_ms == 10.0,
          "Invalid set_config keeps the stored configuration");

    ClarityEnhancer invalid(bad);
    check(!invalid.prepare(kRate, kMaxFrames) && !invalid.is_prepared()
              && invalid.last_error() == ClarityError::attack_invalid,
          "Invalid configuration fails preparation");

    bool names = true;
    for (int e = 0; e <= static_cast<int>(ClarityError::release_invalid); ++e)
        names = names && std::strcmp(dsp::to_string(static_cast<ClarityError>(e)), "unknown") != 0;
    check(names, "Every clarity error has a description");
}

void test_sample_rates()
{
    ClarityEnhancer p(active());
    check(!p.prepare(22049, kMaxFrames) && p.last_error() == ClarityError::sample_rate_invalid
              && !p.prepare(384001, kMaxFrames)
              && p.last_error() == ClarityError::sample_rate_invalid,
          "Sample rates below 22.05 kHz and above 384 kHz rejected");

    bool accepted = true;
    bool edges = true;
    bool stable = true;
    bool below_limit = true;
    for (const std::uint32_t rate : {22050U, 44100U, 48000U, 96000U, 192000U, 384000U}) {
        accepted = accepted && p.prepare(rate, kMaxFrames);
        const double fs = rate;
        edges = edges && p.detail_upper_hz() == std::min(12000.0, 0.45 * fs);
        for (const auto& b : p.bands()) {
            // Poles of 1 + a1 z^-1 + a2 z^-2: radius sqrt(a2) when complex.
            const double disc = b.a1 * b.a1 - 4.0 * b.a2;
            const double radius = disc < 0.0
                ? std::sqrt(b.a2)
                : std::max(std::fabs((-b.a1 + std::sqrt(disc)) / 2.0),
                           std::fabs((-b.a1 - std::sqrt(disc)) / 2.0));
            stable = stable && radius < 1.0;
            below_limit = below_limit && b.centre_hz < 0.45 * fs;
        }
        if (rate == 22050U)
            std::printf("[INFO] 22.05 kHz: detail band 5000 .. %.1f Hz, centre %.1f Hz, Q %.3f\n",
                        p.detail_upper_hz(), p.bands()[2].centre_hz, p.bands()[2].q);
    }
    check(accepted, "22.05 / 44.1 / 48 / 96 / 192 / 384 kHz accepted");
    check(edges, "Detail band upper edge = min(12 kHz, 0.45 fs)");
    check(stable && below_limit, "All band-pass poles inside the unit circle; centres < 0.45 fs");

    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Signal l(kMaxFrames + 1);
    Signal r(kMaxFrames + 1);
    check(p.accepts({l.data(), r.data(), kMaxFrames, kRate})
              && !p.accepts({l.data(), r.data(), kMaxFrames, 44100})
              && !p.accepts({l.data(), r.data(), kMaxFrames + 1, kRate}),
          "accepts() rejects wrong sample rate and excessive block size");
}

// ------------------------------------------------------------------
// Bypass and static properties
// ------------------------------------------------------------------

void test_bypass()
{
    Stereo in{white(5000, 1), white(5000, 2)};
    in.left[17] = std::numeric_limits<float>::quiet_NaN();

    ClarityEnhancer p;   // intensity 0 by default
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Stereo io = in;
    run(p, io);
    check(p.is_bypassed() && p.latency_samples() == 0
              && std::memcmp(io.left.data(), in.left.data(), in.left.size() * sizeof(float)) == 0
              && std::memcmp(io.right.data(), in.right.data(), in.right.size() * sizeof(float)) == 0,
          "Intensity 0 (default): exact bypass, buffers untouched, zero latency");

    ClarityConfig zero = active();
    zero.presence_boost_db = 0.0;
    zero.detail_boost_db = 0.0;
    ClarityEnhancer q(zero);
    static_cast<void>(q.prepare(kRate, kMaxFrames));
    Stereo io2 = in;
    run(q, io2);
    check(q.is_bypassed()
              && std::memcmp(io2.left.data(), in.left.data(), in.left.size() * sizeof(float)) == 0,
          "Both boosts 0 dB: exact bypass");
}

void test_never_attenuates()
{
    ClarityConfig c = active();
    c.presence_boost_db = 6.0;
    c.detail_boost_db = 4.0;
    bool ok = true;
    double min_gain = 10.0;
    for (const std::uint32_t rate : {22050U, 48000U, 384000U}) {
        ClarityEnhancer p(c);
        static_cast<void>(p.prepare(rate, kMaxFrames));
        const double fs = rate;
        const double gp = std::pow(10.0, 6.0 / 20.0) - 1.0;
        const double gd = std::pow(10.0, 4.0 / 20.0) - 1.0;
        for (const auto& [a, b] : {std::array{gp, gd}, std::array{gp, 0.0}, std::array{0.0, gd},
                                   std::array{0.3 * gp, 0.7 * gd}}) {
            for (int k = 0; k <= 512; ++k) {
                const double f = 0.5 * fs * k / 512.0;
                const double g = static_gain(p, f, a, b, fs);
                min_gain = std::min(min_gain, g);
                ok = ok && g >= 1.0 - 1e-12;
            }
        }
        const auto& bands = p.bands();
        for (const auto& b : bands)
            ok = ok && std::abs(band_response(b, 0.0, fs)) < 1e-15
                && std::abs(band_response(b, 0.5 * fs, fs)) < 1e-12
                && std::fabs(std::abs(band_response(b, b.centre_hz, fs)) - 1.0) < 1e-12;
    }
    std::printf("[INFO] Minimum static |H| over 513 freqs x 4 gain sets x 3 rates: %.15f\n", min_gain);
    check(ok, "Static response |1 + Gp BP_p + Gd BP_d| >= 1 everywhere; DC/Nyquist 1; peak 1");
}

void test_dc_and_nyquist()
{
    ClarityConfig c = active();
    c.masking_sensitivity = 1.0;
    c.presence_boost_db = 6.0;
    c.detail_boost_db = 4.0;

    ClarityEnhancer p(c);
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Stereo dc{Signal(48000, 0.5F), Signal(48000, -0.25F)};
    run(p, dc);
    double err = 0.0;
    double peak = 0.0;
    for (std::size_t i = 0; i < dc.left.size(); ++i) {
        peak = std::max(peak, std::fabs(static_cast<double>(dc.left[i])));
        if (i >= 24000)
            err = std::max({err, std::fabs(static_cast<double>(dc.left[i]) - 0.5),
                            std::fabs(static_cast<double>(dc.right[i]) + 0.25)});
    }
    std::printf("[INFO] DC 0.5/-0.25: settled error %.3e, peak |L| %.4f\n", err, peak);
    check(err < 1e-6 && peak < 1.0, "DC passes unchanged after settling (no growth)");

    ClarityEnhancer q(c);
    static_cast<void>(q.prepare(kRate, kMaxFrames));
    Stereo ny{Signal(48000), Signal(48000)};
    for (std::size_t i = 0; i < ny.left.size(); ++i) {
        ny.left[i] = (i % 2 == 0) ? 0.5F : -0.5F;
        ny.right[i] = ny.left[i];
    }
    run(q, ny);
    double ny_err = 0.0;
    for (std::size_t i = 24000; i < ny.left.size(); ++i)
        ny_err = std::max(ny_err, std::fabs(std::fabs(static_cast<double>(ny.left[i])) - 0.5));
    check(ny_err < 1e-6, "Nyquist-rate input passes unchanged after settling");
}

// ------------------------------------------------------------------
// Enhancement and adaptation
// ------------------------------------------------------------------

void test_band_enhancement()
{
    // Strong 400 Hz masker, high sensitivity: both controls saturate at 1.
    ClarityConfig c = active();
    c.masking_sensitivity = 1.0;

    Signal masker(2U * kRate);
    for (std::size_t i = 0; i < masker.size(); ++i)
        masker[i] = static_cast<float>(sine(0.5, 400.0, i));

    bool ok = true;
    for (const double f : {2739.0, 7746.0, 1500.0, 12000.0}) {
        ClarityEnhancer p(c);
        const double measured = probe_gain_db(c, masker, f, &p);
        const double expected = db(static_gain(p, f, p.presence_gain(), p.detail_gain()));
        std::printf("[INFO] Masked probe %5.0f Hz: c_p %.4f c_d %.4f, gain %.3f dB "
                    "(static model %.3f dB)\n", f, p.presence_control(), p.detail_control(),
                    measured, expected);
        ok = ok && p.presence_control() > 0.999 && p.detail_control() > 0.999
            && std::fabs(measured - expected) < 0.05;
        if (f == 2739.0)
            ok = ok && std::fabs(measured - 3.0) < 0.15;   // presence centre ~ configured boost
    }
    check(ok, "Under full masking, probe gains match the analytic response within 0.05 dB");

    // Intensity scales G linearly.
    ClarityEnhancer full(c);
    static_cast<void>(probe_gain_db(c, masker, 2739.0, &full));
    ClarityConfig half_cfg = c;
    half_cfg.intensity = 0.5;
    ClarityEnhancer half(half_cfg);
    static_cast<void>(probe_gain_db(half_cfg, masker, 2739.0, &half));
    check(std::fabs(half.presence_gain() / full.presence_gain() - 0.5) < 1e-9
              && std::fabs(half.detail_gain() / full.detail_gain() - 0.5) < 1e-9,
          "Intensity 0.5 halves both enhancement gains exactly");
}

void test_not_fixed_shelf()
{
    const ClarityConfig c = active();
    const std::size_t n = 2U * kRate;

    Signal masker(n);
    for (std::size_t i = 0; i < n; ++i)
        masker[i] = static_cast<float>(sine(0.5, 400.0, i));
    Signal brightness = bright(n, 7);
    for (float& v : brightness)
        v *= 0.6F;
    const Signal silence(n, 0.0F);

    const double g_masked = probe_gain_db(c, masker, 3000.0);
    const double g_bright = probe_gain_db(c, brightness, 3000.0);
    const double g_silent = probe_gain_db(c, silence, 3000.0);
    std::printf("[INFO] Same 3 kHz probe, default settings at intensity 1: low-mid masker "
                "%.3f dB, bright noise %.3f dB, probe alone %.3f dB\n",
                g_masked, g_bright, g_silent);

    check(g_masked > 2.0 && std::fabs(g_bright) < 0.1 && g_silent < 0.5,
          "Same probe frequency: 2+ dB under masking, ~0 dB with bright content");
    check(g_masked - g_bright > 2.0,
          "Gain depends on measured spectral conditions (not a fixed shelf/EQ)");
}

void test_spectral_balance()
{
    const std::size_t n = 2U * kRate;
    const char* names[] = {"dull", "pink", "white", "bright"};
    const Signal signals[] = {dull(n, 3), pink(n, 5), white(n, 9), bright(n, 4)};

    std::array<double, 4> mp{}, md{}, cp{}, cd{};
    for (std::size_t k = 0; k < 4; ++k) {
        ClarityEnhancer p(active());
        static_cast<void>(p.prepare(kRate, kMaxFrames));
        Stereo io{signals[k], signals[k]};
        run(p, io);
        mp[k] = p.presence_masking_db();
        md[k] = p.detail_masking_db();
        cp[k] = p.presence_control();
        cd[k] = p.detail_control();
        std::printf("[INFO] %-6s noise: M_p %6.2f dB, M_d %6.2f dB -> c_p %.3f, c_d %.3f\n",
                    names[k], mp[k], md[k], cp[k], cd[k]);
    }
    bool ordered = true;
    for (std::size_t k = 1; k < 4; ++k)
        ordered = ordered && mp[k] < mp[k - 1] && md[k] < md[k - 1]
            && cp[k] <= cp[k - 1] && cd[k] <= cd[k - 1];
    check(ordered, "Masking and control ordered dull > pink > white > bright");
    check(cp[0] > 0.3 && cd[0] > 0.5 && cp[2] < 0.05 && cd[3] == 0.0,
          "Dull material enhanced, white/bright material left (almost) unchanged");

    // Sensitivity: higher sensitivity never lowers the control.
    double previous = -1.0;
    bool monotonic = true;
    for (const double s : {0.0, 0.25, 0.5, 0.75, 1.0}) {
        ClarityConfig c = active();
        c.masking_sensitivity = s;
        ClarityEnhancer p(c);
        static_cast<void>(p.prepare(kRate, kMaxFrames));
        Stereo io{signals[1], signals[1]};
        run(p, io);
        monotonic = monotonic && p.presence_control() >= previous;
        if (s == 0.0 || s == 1.0)
            std::printf("[INFO] Pink noise, sensitivity %.1f: threshold %.1f dB, c_p %.3f\n",
                        s, p.threshold_db(), p.presence_control());
        previous = p.presence_control();
    }
    check(monotonic, "Higher masking sensitivity gives equal or stronger control");
}

// Bright noise (target 0) -> 400 Hz masker (target ~0.96) -> bright noise.
// Default sensitivity: bright noise (M_p ~ -8.5 dB) stays well below the
// threshold (-3 dB), so the release target is exactly 0.
struct StepResult {
    double rise_ms;
    double fall_ms;
    bool bounded;
};

StepResult step_response(double attack_ms, double release_ms)
{
    ClarityConfig c = active();
    c.attack_ms = attack_ms;
    c.release_ms = release_ms;

    const std::size_t n = 4U * kRate;
    const Signal b = bright(n, 11);
    Stereo io{Signal(n), Signal(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const bool masked = i >= kRate && i < 3U * kRate;
        io.left[i] = static_cast<float>((masked ? sine(0.5, 400.0, i) : 0.0)
                                        + (masked ? 0.02 : 1.0) * static_cast<double>(b[i]));
    }
    io.right = io.left;

    ClarityEnhancer p(c);
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    std::vector<double> control(n);
    bool bounded = true;
    for (std::size_t i = 0; i < n; ++i) {
        p.process({io.left.data() + i, io.right.data() + i, 1, kRate});
        control[i] = p.presence_control();
        bounded = bounded && control[i] >= 0.0 && control[i] <= 1.0;
    }

    const double before = control[kRate - 1];
    const double top = control[3U * kRate - 1];
    const double after = 0.0;   // release target is exactly 0 (bright noise)
    std::size_t rise = 0;
    for (std::size_t i = kRate; i < 3U * kRate && rise == 0; ++i)
        if (control[i] >= before + 0.632 * (top - before))
            rise = i - kRate + 1;
    std::size_t fall = 0;
    for (std::size_t i = 3U * kRate; i < n && fall == 0; ++i)
        if (control[i] <= after + 0.368 * (top - after))
            fall = i - 3U * kRate + 1;

    return {static_cast<double>(rise) * 1000.0 / kRate,
            static_cast<double>(fall) * 1000.0 / kRate, bounded};
}

void test_attack_release()
{
    bool attack_ok = true;
    bool release_ok = true;
    bool bounded = true;
    std::array<double, 3> rises{};
    std::array<double, 3> falls{};
    const double attacks[] = {5.0, 20.0, 50.0};
    const double releases[] = {50.0, 150.0, 500.0};
    for (std::size_t k = 0; k < 3; ++k) {
        const StepResult r = step_response(attacks[k], releases[k]);
        rises[k] = r.rise_ms;
        falls[k] = r.fall_ms;
        bounded = bounded && r.bounded;
        std::printf("[INFO] Attack %4.0f ms: 63%% rise %.2f ms; release %4.0f ms: 63%% fall "
                    "%.2f ms\n", attacks[k], r.rise_ms, releases[k], r.fall_ms);
        // One-pole time constant plus up to 15 ms detector (10 ms energy) delay.
        attack_ok = attack_ok && r.rise_ms > 0.5 * attacks[k] && r.rise_ms < attacks[k] + 15.0;
        release_ok = release_ok && r.fall_ms > 0.8 * releases[k]
            && r.fall_ms < releases[k] + 30.0;
    }
    check(attack_ok && rises[0] < rises[1] && rises[1] < rises[2],
          "Rise time follows the attack time (63% within tau + 15 ms detector delay)");
    check(release_ok && falls[0] < falls[1] && falls[1] < falls[2],
          "Fall time follows the release time (63% within tau + 30 ms)");
    check(bounded, "Control stays within [0, 1] (no overshoot beyond the range)");
}

// ------------------------------------------------------------------
// Stereo
// ------------------------------------------------------------------

void test_stereo()
{
    const std::size_t n = kRate;
    const Signal a = dull(n, 21);
    const Signal b = white(n, 22, 0.3F);

    // Linked detector: content in L only vs R only gives identical controls.
    ClarityEnhancer pl(active());
    ClarityEnhancer pr(active());
    static_cast<void>(pl.prepare(kRate, kMaxFrames));
    static_cast<void>(pr.prepare(kRate, kMaxFrames));
    Stereo left_only{a, Signal(n, 0.0F)};
    Stereo right_only{Signal(n, 0.0F), a};
    run(pl, left_only);
    run(pr, right_only);
    check(pl.presence_control() == pr.presence_control()
              && pl.detail_control() == pr.detail_control()
              && left_only.left == right_only.right && right_only.left == left_only.right,
          "Linked detector: L-only and R-only content give identical controls, mirrored output");

    ClarityEnhancer p1(active());
    ClarityEnhancer p2(active());
    static_cast<void>(p1.prepare(kRate, kMaxFrames));
    static_cast<void>(p2.prepare(kRate, kMaxFrames));
    Stereo ab{a, b};
    Stereo ba{b, a};
    run(p1, ab);
    run(p2, ba);
    check(ab.left == ba.right && ab.right == ba.left,
          "Swapping L/R inputs swaps the outputs bit-exactly");

    ClarityEnhancer pm(active());
    static_cast<void>(pm.prepare(kRate, kMaxFrames));
    Stereo mono{a, a};
    run(pm, mono);
    check(mono.left == mono.right, "Mono input gives bit-exact mono output");

    // Side-only input (R = -L) stays side-only.
    Signal neg(n);
    for (std::size_t i = 0; i < n; ++i)
        neg[i] = -a[i];
    ClarityEnhancer ps(active());
    static_cast<void>(ps.prepare(kRate, kMaxFrames));
    Stereo side{a, neg};
    run(ps, side);
    bool side_only = true;
    for (std::size_t i = 0; i < n; ++i)
        side_only = side_only && side.left[i] == -side.right[i];
    check(side_only, "Side-only input stays side-only (L_out = -R_out)");

    // The same linked gain is applied to both channels: output mid equals
    // the mono-processed mid within float rounding when the control is the
    // same (mono input with matching energy).
    ClarityEnhancer pa(active());
    static_cast<void>(pa.prepare(kRate, kMaxFrames));
    Stereo pair{a, a};
    run(pa, pair);
    check(pa.presence_control() == pm.presence_control() && pair.left == mono.left,
          "Processing is deterministic for identical stereo content");
}

// ------------------------------------------------------------------
// Blocks, reset, robustness
// ------------------------------------------------------------------

void test_blocks_and_reset()
{
    const Stereo in{dull(30000, 31), pink(30000, 32)};
    const ClarityConfig c = active();

    ClarityEnhancer whole(c);
    static_cast<void>(whole.prepare(kRate, kMaxFrames));
    Stereo ref = in;
    run(whole, ref, {480});

    ClarityEnhancer split(c);
    static_cast<void>(split.prepare(kRate, kMaxFrames));
    Stereo io = in;
    run(split, io, {1, 7, 480, 3, 100, 2, 255, 64});
    check(io.left == ref.left && io.right == ref.right,
          "Irregular block sizes bit-identical to 480-frame blocks");

    Stereo again = in;
    run(split, again);
    check(again.left != ref.left, "Without reset, filter and detector state carry over");

    split.reset();
    check(split.presence_control() == 0.0 && split.detail_control() == 0.0,
          "reset() clears the controls");
    Stereo after = in;
    run(split, after);
    check(after.left == ref.left && after.right == ref.right,
          "After reset, output bit-identical to a freshly prepared processor");
}

void test_non_finite()
{
    Stereo clean{dull(20000, 41), white(20000, 42, 0.5F)};
    Stereo dirty = clean;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (const std::size_t i : {std::size_t{3}, std::size_t{900}, std::size_t{15000}}) {
        dirty.left[i] = nan;
        dirty.right[i + 1] = inf;
        dirty.left[i + 2] = -inf;
        clean.left[i] = 0.0F;
        clean.right[i + 1] = 0.0F;
        clean.left[i + 2] = 0.0F;
    }

    ClarityEnhancer a(active());
    ClarityEnhancer b(active());
    static_cast<void>(a.prepare(kRate, kMaxFrames));
    static_cast<void>(b.prepare(kRate, kMaxFrames));
    run(a, dirty);
    run(b, clean);

    const auto finite = [](const Stereo& s) {
        const auto f = [](float v) { return std::isfinite(v); };
        return std::all_of(s.left.begin(), s.left.end(), f)
            && std::all_of(s.right.begin(), s.right.end(), f);
    };
    check(finite(dirty) && std::isfinite(a.presence_control()), "NaN/inf input gives finite output");
    check(dirty.left == clean.left && dirty.right == clean.right
              && a.presence_control() == b.presence_control(),
          "Non-finite samples processed exactly as zeros (no filter/envelope poisoning)");
}

// Content followed by silence: filter states decay into exact zero (flush
// below 1e-30) and no subnormal floats are ever produced.
void test_silence_flushed()
{
    ClarityEnhancer p(active());
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Stereo io{dull(kRate, 61), white(kRate, 62, 0.5F)};
    for (std::size_t i = 0; i < io.left.size(); ++i)
        io.left[i] = static_cast<float>(static_cast<double>(io.left[i]) + sine(0.5, 400.0, i));
    io.left.resize(6U * kRate, 0.0F);
    io.right.resize(6U * kRate, 0.0F);
    run(p, io);

    std::size_t last_nonzero = 0;
    std::size_t subnormal = 0;
    for (std::size_t i = 0; i < io.left.size(); ++i) {
        for (const float v : {io.left[i], io.right[i]}) {
            if (v != 0.0F)
                last_nonzero = i;
            if (std::fpclassify(v) == FP_SUBNORMAL)
                ++subnormal;
        }
    }
    std::printf("[INFO] Silence after content: last nonzero output at %.3f s, subnormal "
                "outputs %zu\n", static_cast<double>(last_nonzero) / kRate, subnormal);
    check(subnormal == 0 && last_nonzero < 3U * kRate,
          "Silence after content reaches exact zero with no subnormal output (flush)");
}

void test_extreme_and_stability()
{
    ClarityConfig c = active();
    c.presence_boost_db = 6.0;
    c.detail_boost_db = 4.0;
    c.masking_sensitivity = 1.0;
    c.attack_ms = 1.0;
    c.release_ms = 20.0;

    ClarityEnhancer p(c);
    static_cast<void>(p.prepare(kRate, kMaxFrames));
    Stereo io{white(48000, 51, 1.0e30F), white(48000, 52, 1.0e30F)};
    for (std::size_t i = 0; i < 2000; ++i) {
        io.left[i] = (i % 3 == 0) ? std::numeric_limits<float>::max()
                                  : -std::numeric_limits<float>::max();
        io.right[i] = -io.left[i];
    }
    run(p, io);
    bool finite = std::isfinite(p.presence_control());
    for (std::size_t i = 0; i < io.left.size(); ++i)
        finite = finite && std::isfinite(io.left[i]) && std::isfinite(io.right[i]);
    check(finite, "Finite output for +/-FLT_MAX and 1e30 noise at maximum settings");

    // 30 s of full-scale mixed content at maximum settings.
    ClarityEnhancer q(c);
    static_cast<void>(q.prepare(kRate, kMaxFrames));
    const std::size_t n = 30U * kRate;
    const Signal noise = white(n, 53);
    Stereo s{Signal(n), Signal(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double mix = sine(0.4, 300.0, i) + sine(0.2, 3000.0, i)
                         + 0.3 * static_cast<double>(noise[i]);
        s.left[i] = static_cast<float>(mix);
        s.right[i] = static_cast<float>(0.5 * mix);
    }
    run(q, s);
    double peak = 0.0;
    double first = 0.0, last = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double v = std::fabs(static_cast<double>(s.left[i]));
        peak = std::max(peak, v);
        if (i >= kRate && i < 6U * kRate)   // 5 s, same length as the last window
            first += v * v;
        if (i >= 25U * kRate)
            last += v * v;
    }
    std::printf("[INFO] 30 s full-scale mix at maximum settings: input peak <= 0.9, output "
                "peak %.3f, energy drift %.4f dB\n", peak, 10.0 * std::log10(last / first));
    check(peak < 0.9 * 2.6 && std::fabs(10.0 * std::log10(last / first)) < 0.1,
          "Long run stays bounded (peak <= 2.6 x input bound, no energy drift)");
}

} // namespace

int main()
{
    test_configuration();
    test_sample_rates();
    test_bypass();
    test_never_attenuates();
    test_dc_and_nyquist();
    test_band_enhancement();
    test_not_fixed_shelf();
    test_spectral_balance();
    test_attack_release();
    test_stereo();
    test_blocks_and_reset();
    test_non_finite();
    test_silence_flushed();
    test_extreme_and_stability();

    return ciayn::test::finish("CiAYN ClarityEnhancer");
}
