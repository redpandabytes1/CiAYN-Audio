// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic tests for the PipeWire-independent StereoBridge.
// No PipeWire server, threads, sleeps or timing: in-flight callbacks are
// simulated with StereoBridge::CallbackScope.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/dsp/denormal_guard.hpp>
#include <ciayn/dsp/effect_chain.hpp>

#include "test_check.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using ciayn::backend::CallbackStatus;
using ciayn::backend::PortBuffer;
using ciayn::backend::Preset;
using ciayn::backend::ServiceResult;
using ciayn::backend::StereoBridge;
using ciayn::dsp::AudioBlock;
using ciayn::dsp::EffectChain;
using ciayn::test::check;

constexpr std::uint32_t kRate = 48000;
constexpr float kGarbage = 12345.0F;

// Deterministic stereo test signal: different tones per channel plus a
// small pseudo-random component, so L/R swaps are detectable.
struct Signal {
    std::vector<float> left;
    std::vector<float> right;

    explicit Signal(std::size_t frames, float amplitude = 0.4F)
        : left(frames), right(frames)
    {
        std::uint32_t seed = 12345U;
        for (std::size_t i = 0; i < frames; ++i) {
            seed = seed * 1664525U + 1013904223U;
            const float noise = (static_cast<float>(seed >> 8) / 16777216.0F - 0.5F) * 0.1F;
            const double t = static_cast<double>(i) / kRate;
            left[i] = amplitude * static_cast<float>(std::sin(2.0 * M_PI * 1000.0 * t)) + noise;
            right[i] = amplitude * 0.5F * static_cast<float>(std::sin(2.0 * M_PI * 3000.0 * t))
                - noise;
        }
    }
};

// Reference: a directly driven EffectChain with the same preset.
struct Reference {
    EffectChain chain;
    std::vector<float> left;
    std::vector<float> right;

    Reference(Preset preset, std::uint32_t rate = kRate)
    {
        static_cast<void>(ciayn::backend::apply_preset(chain, preset));
        static_cast<void>(chain.prepare(rate, StereoBridge::max_frames));
    }

    // Processes [offset, offset + n) of the signal (n <= max_frames), or zeros.
    void run(const Signal* s, std::size_t offset, std::uint32_t n, std::uint32_t rate = kRate)
    {
        left.assign(n, 0.0F);
        right.assign(n, 0.0F);
        if (s != nullptr) {
            for (std::uint32_t i = 0; i < n; ++i) {
                left[i] = s->left[offset + i];
                right[i] = s->right[offset + i];
            }
        }
        chain.process(AudioBlock{left.data(), right.data(), n, rate});
    }
};

// Output buffers for one cycle, pre-filled with garbage.
struct Outputs {
    std::vector<float> left;
    std::vector<float> right;

    explicit Outputs(std::uint32_t capacity) : left(capacity, kGarbage), right(capacity, kGarbage) {}

    PortBuffer l() noexcept { return {left.data(), static_cast<std::uint32_t>(left.size())}; }
    PortBuffer r() noexcept { return {right.data(), static_cast<std::uint32_t>(right.size())}; }
};

PortBuffer input(const std::vector<float>& v, std::size_t offset, std::uint32_t n) noexcept
{
    return {const_cast<float*>(v.data() + offset), n};
}

bool all_equal(const float* data, std::uint32_t n, float value) noexcept
{
    for (std::uint32_t i = 0; i < n; ++i)
        if (data[i] != value)
            return false;
    return true;
}

bool same(const float* a, const float* b, std::uint32_t n) noexcept
{
    for (std::uint32_t i = 0; i < n; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

// Bridge prepared and processing at kRate.
void start(StereoBridge& bridge, Preset preset)
{
    static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), preset));
    Outputs out(64);
    Signal s(64);
    // The first callback observes the rate (silence), service() prepares.
    static_cast<void>(bridge.process(input(s.left, 0, 64), input(s.right, 0, 64), out.l(), out.r(),
                                     64, 1, kRate));
    static_cast<void>(bridge.service());
}

std::uint64_t count(const std::atomic<std::uint64_t>& c) noexcept
{
    return c.load(std::memory_order_relaxed);
}

void test_presets()
{
    Preset p = Preset::demo;
    check(ciayn::backend::parse_preset("neutral", p) && p == Preset::neutral
              && ciayn::backend::parse_preset("demo", p) && p == Preset::demo
              && !ciayn::backend::parse_preset("loud", p) && !ciayn::backend::parse_preset("", p)
              && !ciayn::backend::parse_preset(nullptr, p) && p == Preset::demo,
          "parse_preset() accepts exactly 'neutral' and 'demo'");

    EffectChain neutral;
    EffectChain demo;
    const bool ok = ciayn::backend::apply_preset(neutral, Preset::neutral)
        && ciayn::backend::apply_preset(demo, Preset::demo) && neutral.prepare(kRate, 1024)
        && demo.prepare(kRate, 1024);
    check(ok, "Both presets are valid configurations and prepare at 48 kHz");

    check(neutral.latency_samples() == 751 && neutral.equalizer().config().bands.empty()
              && neutral.clarity().is_bypassed() && neutral.surround().is_bypassed()
              && neutral.reverb().is_bypassed() && neutral.limiter().config().ceiling_db == -1.0,
          "neutral: flat FIR, clarity/surround/reverb bypassed, limiter -1 dBFS, latency 751");

    check(demo.latency_samples() == 751 && demo.equalizer().config().bands.size() == 3
              && !demo.clarity().is_bypassed() && !demo.surround().is_bypassed()
              && !demo.reverb().is_bypassed(),
          "demo: EQ bands, clarity, surround and reverb all active; limiter last");

    // neutral = pure 751-sample delay at moderate level.
    StereoBridge bridge;
    start(bridge, Preset::neutral);
    Signal s(4096);
    Outputs out(4096);
    static_cast<void>(bridge.process(input(s.left, 0, 4096), input(s.right, 0, 4096), out.l(),
                                     out.r(), 4096, 1, kRate));
    bool delayed = all_equal(out.left.data(), 751, 0.0F);
    for (std::uint32_t i = 751; i < 4096; ++i)
        delayed = delayed && out.left[i] == s.left[i - 751] && out.right[i] == s.right[i - 751];
    check(delayed, "neutral preset through the bridge is an exact 751-sample delay");

    StereoBridge demo_bridge;
    start(demo_bridge, Preset::demo);
    Outputs dout(4096);
    static_cast<void>(demo_bridge.process(input(s.left, 0, 4096), input(s.right, 0, 4096),
                                          dout.l(), dout.r(), 4096, 1, kRate));
    bool differs = false;
    for (std::uint32_t i = 751; i < 4096; ++i)
        differs = differs || dout.left[i] != s.left[i - 751];
    check(differs, "demo preset changes the signal");
}

void test_equivalence(Preset preset, const char* name)
{
    StereoBridge bridge;
    start(bridge, preset);
    Reference ref(preset);

    const std::uint32_t sizes[] = {32, 1024, 256, 2048, 1, 480, 1024, 64, 333, 1024};
    std::size_t total = 0;
    for (std::uint32_t n : sizes)
        total += n;
    Signal s(total);

    bool equal = true;
    bool both_channels_differ = false;
    std::size_t offset = 0;
    for (std::uint32_t n : sizes) {
        Outputs out(n);
        const auto status = bridge.process(input(s.left, offset, n), input(s.right, offset, n),
                                           out.l(), out.r(), n, 1, kRate);
        ref.run(&s, offset, n);
        equal = equal && status == CallbackStatus::processed
            && same(out.left.data(), ref.left.data(), n) && same(out.right.data(), ref.right.data(), n);
        for (std::uint32_t i = 0; i < n; ++i)
            both_channels_differ = both_channels_differ || out.left[i] != out.right[i];
        offset += n;
    }
    check(equal && both_channels_differ, name);
}

void test_channel_mapping()
{
    StereoBridge bridge;
    start(bridge, Preset::neutral);
    constexpr std::uint32_t n = 1024;
    std::vector<float> left(n, 0.25F);
    std::vector<float> right(n, -0.5F);
    Outputs out(n);
    static_cast<void>(bridge.process(input(left, 0, n), input(right, 0, n), out.l(), out.r(), n,
                                     1, kRate));
    check(out.left[800] == 0.25F && out.right[800] == -0.5F && out.left[0] == 0.0F,
          "Input FL reaches output FL and input FR reaches output FR (no swap)");
}

void test_missing_inputs()
{
    StereoBridge bridge;
    start(bridge, Preset::neutral);
    constexpr std::uint32_t n = 1024;
    std::vector<float> right(n, -0.5F);
    Outputs out(n);
    static_cast<void>(bridge.process({}, input(right, 0, n), out.l(), out.r(), n, 1, kRate));
    check(all_equal(out.left.data(), n, 0.0F) && out.right[900] == -0.5F
              && count(bridge.counters().missing_input) == 1,
          "Missing input buffer is read as silence; the other channel is unaffected");

    // Short input: only 100 valid samples of a 1024 cycle.
    StereoBridge b2;
    start(b2, Preset::neutral);
    std::vector<float> left(n, 0.25F);
    Outputs o2(2 * n);
    static_cast<void>(b2.process(input(left, 0, 100), input(left, 0, n), o2.l(), o2.r(), n, 1, kRate));
    Outputs o3(n);
    static_cast<void>(b2.process(input(left, 0, n), input(left, 0, n), o3.l(), o3.r(), n, 1, kRate));
    // Output delayed by 751: o3 holds input frames 273..1296 of the stream.
    // Left stream: 100 x 0.25, 924 x 0, then 0.25 ...
    bool padded = o3.left[0] == 0.0F;            // stream frame 273: zero-padded region
    padded = padded && o3.left[1023] == 0.25F;   // stream frame 1296: next cycle
    padded = padded && all_equal(o2.left.data() + n, n, kGarbage);   // beyond n untouched
    check(padded && count(b2.counters().short_input) == 1,
          "Short input is zero-padded to the cycle length; nothing beyond n is written");
}

void test_missing_outputs()
{
    constexpr std::uint32_t n = 1024;
    Signal s(4 * n);

    // One output missing in cycle 2: the other output is correct and the
    // chain stays in step (cycle 3 matches the reference on both channels).
    StereoBridge bridge;
    start(bridge, Preset::demo);
    Reference ref(Preset::demo);
    bool ok = true;
    for (std::uint32_t c = 0; c < 3; ++c) {
        Outputs out(n);
        PortBuffer out_left = c == 1 ? PortBuffer{} : out.l();
        static_cast<void>(bridge.process(input(s.left, c * n, n), input(s.right, c * n, n),
                                         out_left, out.r(), n, 1, kRate));
        ref.run(&s, c * n, n);
        ok = ok && same(out.right.data(), ref.right.data(), n);
        if (c != 1)
            ok = ok && same(out.left.data(), ref.left.data(), n);
        else
            ok = ok && all_equal(out.left.data(), n, kGarbage);   // nothing to write to
    }
    check(ok && count(bridge.counters().missing_output) == 1,
          "One missing output: processed via scratch; other output correct; state stays in step");

    // Both outputs missing in cycle 2: the chain still advances.
    StereoBridge b2;
    start(b2, Preset::demo);
    Reference r2(Preset::demo);
    ok = true;
    for (std::uint32_t c = 0; c < 3; ++c) {
        Outputs out(n);
        const auto status = c == 1
            ? b2.process(input(s.left, c * n, n), input(s.right, c * n, n), {}, {}, n, 1, kRate)
            : b2.process(input(s.left, c * n, n), input(s.right, c * n, n), out.l(), out.r(), n,
                         1, kRate);
        r2.run(&s, c * n, n);
        ok = ok && status == CallbackStatus::processed;
        if (c != 1)
            ok = ok && same(out.left.data(), r2.left.data(), n)
                && same(out.right.data(), r2.right.data(), n);
    }
    check(ok, "Both outputs missing: the chain still advances by the cycle length");

    // Output smaller than the cycle: zeros over its capacity, never partial
    // or stale audio; the other output and the state are unaffected.
    StereoBridge b3;
    start(b3, Preset::demo);
    Reference r3(Preset::demo);
    ok = true;
    for (std::uint32_t c = 0; c < 3; ++c) {
        Outputs out(n);
        // Advertises n/2 frames of capacity; the second half is a guard
        // region that must never be written.
        Outputs small(n);
        PortBuffer out_left = c == 1 ? PortBuffer{small.left.data(), n / 2} : out.l();
        static_cast<void>(b3.process(input(s.left, c * n, n), input(s.right, c * n, n), out_left,
                                     out.r(), n, 1, kRate));
        r3.run(&s, c * n, n);
        ok = ok && same(out.right.data(), r3.right.data(), n);
        if (c == 1)
            ok = ok && all_equal(small.left.data(), n / 2, 0.0F)
                && all_equal(small.left.data() + n / 2, n / 2, kGarbage);
        else
            ok = ok && same(out.left.data(), r3.left.data(), n);
    }
    check(ok && count(b3.counters().small_output) == 1,
          "Output smaller than the cycle: zeros within its capacity, nothing written beyond it; "
          "other output and state stay correct");
}

void test_not_ready_and_rates()
{
    constexpr std::uint32_t n = 256;
    Signal s(n);
    StereoBridge bridge;

    Outputs out(n);
    check(bridge.process(input(s.left, 0, n), input(s.right, 0, n), out.l(), out.r(), n, 1, kRate)
                  == CallbackStatus::not_ready
              && all_equal(out.left.data(), n, 0.0F) && all_equal(out.right.data(), n, 0.0F)
              && !bridge.chain().is_prepared() && bridge.observed_rate() == kRate,
          "Before preparation: exact silence (no stale data), rate observed, chain untouched");

    check(bridge.service() == ServiceResult::prepared && bridge.is_ready()
              && bridge.prepared_rate() == kRate && bridge.chain().is_prepared()
              && bridge.latency_samples() == 751,
          "service() prepares the chain at the observed rate (latency 751 at 48 kHz)");
    check(bridge.service() == ServiceResult::idle, "service() is idle when nothing changed");

    // Graph rate changes to 44.1 kHz: silence, chain not advanced, then re-prepare.
    Reference ref(Preset::neutral, 44100);
    Outputs o1(n);
    const auto status = bridge.process(input(s.left, 0, n), input(s.right, 0, n), o1.l(), o1.r(),
                                       n, 1, 44100);
    check(status == CallbackStatus::rate_mismatch && all_equal(o1.left.data(), n, 0.0F)
              && all_equal(o1.right.data(), n, 0.0F)
              && count(bridge.counters().rate_mismatch) == 1,
          "Rate change: silence instead of processing at the wrong prepared rate");

    check(bridge.service() == ServiceResult::prepared && bridge.prepared_rate() == 44100
              && bridge.latency_samples() == 511 + 221,
          "service() re-prepares at 44.1 kHz (latency 511 + round(5 ms * 44.1k) = 732)");

    Outputs o2(n);
    ref.run(&s, 0, n, 44100);
    check(bridge.process(input(s.left, 0, n), input(s.right, 0, n), o2.l(), o2.r(), n, 1, 44100)
                  == CallbackStatus::processed
              && same(o2.left.data(), ref.left.data(), n),
          "After re-preparation the chain processes from a fresh state at the new rate");

    // Unsupported rates: prepare fails, silence, no retry every tick.
    for (std::uint32_t bad : {16000U, 384000U}) {
        Outputs o3(n);
        static_cast<void>(bridge.process(input(s.left, 0, n), input(s.right, 0, n), o3.l(),
                                         o3.r(), n, 1, bad));
        const auto r1 = bridge.service();
        const auto r2 = bridge.service();
        Outputs o4(n);
        const auto st = bridge.process(input(s.left, 0, n), input(s.right, 0, n), o4.l(), o4.r(),
                                       n, 1, bad);
        check(r1 == ServiceResult::prepare_failed && r2 == ServiceResult::idle
                  && !bridge.is_ready() && bridge.failed_rate() == bad
                  && st == CallbackStatus::not_ready && all_equal(o4.left.data(), n, 0.0F),
              bad == 16000U ? "16 kHz rejected: prepare_failed once, then idle; output silent"
                            : "384 kHz rejected: prepare_failed once, then idle; output silent");
    }

    // Back to a supported rate: recovers.
    Outputs o5(n);
    static_cast<void>(bridge.process(input(s.left, 0, n), input(s.right, 0, n), o5.l(), o5.r(), n,
                                     1, kRate));
    check(bridge.service() == ServiceResult::prepared && bridge.prepared_rate() == kRate
              && bridge.failed_rate() == 0,
          "After an unsupported rate, returning to 48 kHz re-prepares and resumes");
}

void test_quiescence_and_stop()
{
    constexpr std::uint32_t n = 128;
    Signal s(n);
    StereoBridge bridge;
    start(bridge, Preset::neutral);

    // A rate change is observed while a callback is (simulated as) in flight.
    Outputs o1(n);
    static_cast<void>(bridge.process(input(s.left, 0, n), input(s.right, 0, n), o1.l(), o1.r(), n,
                                     1, 44100));
    {
        const StereoBridge::CallbackScope in_flight(bridge);
        const auto r1 = bridge.service();
        const auto r2 = bridge.service();
        check(r1 == ServiceResult::waiting_for_quiescence
                  && r2 == ServiceResult::waiting_for_quiescence && bridge.in_flight() == 1
                  && bridge.prepared_rate() == kRate && !bridge.is_ready()
                  && !in_flight.ready(),
              "With a callback in flight, service() defers (no prepare, no wait) and processing "
              "is disabled");
    }
    check(bridge.in_flight() == 0 && bridge.service() == ServiceResult::prepared
              && bridge.prepared_rate() == 44100,
          "Once no callback is in flight, the next service() prepares");

    // Shutdown latch.
    check(bridge.stop() && !bridge.is_ready() && bridge.is_stopped(),
          "stop() disables processing and reports no callback in flight");
    Outputs o2(n);
    const auto st = bridge.process(input(s.left, 0, n), input(s.right, 0, n), o2.l(), o2.r(), n, 1,
                                   44100);
    check(st == CallbackStatus::not_ready && all_equal(o2.left.data(), n, 0.0F)
              && bridge.service() == ServiceResult::idle && !bridge.is_ready(),
          "After stop(): silence, and service() never re-enables processing");

    StereoBridge b2;
    start(b2, Preset::neutral);
    {
        const StereoBridge::CallbackScope in_flight(b2);
        check(!b2.stop(), "stop() reports a callback still in flight");
    }
    check(b2.stop() && b2.in_flight() == 0, "stop() reports quiescence once it has finished");
}

void test_invalid_cycles()
{
    StereoBridge bridge;
    start(bridge, Preset::neutral);
    std::vector<float> in(16, 0.5F);
    bool ok = true;
    const std::uint64_t durations[] = {0, (std::uint64_t{1} << 31) + 1, 16, 16};
    const std::uint32_t nums[] = {1, 1, 2, 1};
    const std::uint32_t denoms[] = {kRate, kRate, kRate, 0};
    for (int i = 0; i < 4; ++i) {
        Outputs out(16);
        ok = ok
            && bridge.process(input(in, 0, 16), input(in, 0, 16), out.l(), out.r(), durations[i],
                              nums[i], denoms[i])
                == CallbackStatus::invalid_duration
            && all_equal(out.left.data(), 16, kGarbage) && all_equal(out.right.data(), 16, kGarbage);
    }
    check(ok && count(bridge.counters().invalid_duration) == 4 && bridge.observed_rate() == kRate,
          "Zero / oversized duration and invalid rate fraction: nothing written, no state change");
}

void test_large_quantum()
{
    constexpr std::uint32_t n = 20000;   // > max_frames: three chunks
    Signal s(n);
    StereoBridge bridge;
    start(bridge, Preset::demo);
    Reference ref(Preset::demo);

    Outputs out(n);
    const auto st = bridge.process(input(s.left, 0, n), input(s.right, 0, n), out.l(), out.r(), n,
                                   1, kRate);
    std::vector<float> rl;
    std::vector<float> rr;
    for (std::uint32_t off = 0; off < n; off += StereoBridge::max_frames) {
        const std::uint32_t c = std::min(StereoBridge::max_frames, n - off);
        ref.run(&s, off, c);
        rl.insert(rl.end(), ref.left.begin(), ref.left.end());
        rr.insert(rr.end(), ref.right.begin(), ref.right.end());
    }
    check(st == CallbackStatus::processed && same(out.left.data(), rl.data(), n)
              && same(out.right.data(), rr.data(), n) && count(bridge.counters().chunked) == 1
              && bridge.max_observed_frames() == n,
          "Cycle of 20000 frames (> 8192) is processed in chunks, bit-identical to the reference");
}

void test_non_finite()
{
    constexpr std::uint32_t n = 1024;
    StereoBridge bridge;
    start(bridge, Preset::demo);
    StereoBridge zeros;
    start(zeros, Preset::demo);

    std::vector<float> bad(n, std::numeric_limits<float>::quiet_NaN());
    for (std::uint32_t i = 0; i < n; i += 3)
        bad[i] = std::numeric_limits<float>::infinity();
    std::vector<float> zero(n, 0.0F);

    bool ok = true;
    for (int c = 0; c < 3; ++c) {
        Outputs a(n);
        Outputs b(n);
        static_cast<void>(bridge.process(input(bad, 0, n), input(bad, 0, n), a.l(), a.r(), n, 1, kRate));
        static_cast<void>(zeros.process(input(zero, 0, n), input(zero, 0, n), b.l(), b.r(), n, 1, kRate));
        ok = ok && same(a.left.data(), b.left.data(), n) && same(a.right.data(), b.right.data(), n);
        for (std::uint32_t i = 0; i < n; ++i)
            ok = ok && std::isfinite(a.left[i]) && std::isfinite(a.right[i]);
    }
    check(ok, "NaN/inf input gives finite output, identical to processing silence");
}

// Subnormal (denormal) input, e.g. the tail of a player's fade-out, must not
// reach the arithmetic as subnormals: on x86 every operation on one takes a
// slow path, and the 8191-tap EQ then needs ~90 ms for a 21 ms cycle, so the
// real-time thread never sleeps and the kernel's RLIMIT_RTTIME kills the
// engine (2026-12-11). process() flushes subnormals to zero (FTZ/DAZ) for the
// duration of the callback and restores the caller's mode afterwards.
// Deterministic: checks the values and the mode, not the time.
void test_subnormal_input()
{
    constexpr std::uint32_t n = 1024;
    StereoBridge bridge;
    static_cast<void>(ciayn::backend::apply_preset(bridge.chain(), Preset::demo));
    ciayn::dsp::FirEqualizerConfig eq;
    eq.tap_count = ciayn::dsp::FirEqualizerConfig::max_tap_count;
    eq.bands = {{1000.0, 6.0, 1.0}, {60.0, 5.0, 2.0}};
    const bool configured = bridge.chain().equalizer().set_config(eq) == ciayn::dsp::FirEqError::none;
    {   // as start(), without re-applying the preset (it would replace the EQ)
        Outputs out(64);
        std::vector<float> z(64, 0.0F);
        static_cast<void>(bridge.process(input(z, 0, 64), input(z, 0, 64), out.l(), out.r(), 64, 1, kRate));
        static_cast<void>(bridge.service());
    }

    std::vector<float> tiny(n);
    for (std::uint32_t i = 0; i < n; ++i)
        tiny[i] = (i % 2 == 0 ? 1.0F : -1.0F) * 1e-40F * static_cast<float>(1 + i % 7);
    const bool input_subnormal = std::fpclassify(tiny[1]) == FP_SUBNORMAL;

    using ciayn::dsp::DenormalGuard;
    const auto mode_before = DenormalGuard::control(DenormalGuard::current_mode());
    bool processed = true;
    std::size_t subnormal_out = 0;
    for (int c = 0; c < 12; ++c) {   // > 8191 taps + latency: the EQ history is all subnormal
        Outputs out(n);
        processed = processed
            && bridge.process(input(tiny, 0, n), input(tiny, 0, n), out.l(), out.r(), n, 1, kRate)
                == CallbackStatus::processed;
        for (std::uint32_t i = 0; i < n; ++i)
            subnormal_out += (std::fpclassify(out.left[i]) == FP_SUBNORMAL)
                + (std::fpclassify(out.right[i]) == FP_SUBNORMAL);
    }
    const bool mode_restored = DenormalGuard::control(DenormalGuard::current_mode()) == mode_before;

    check(configured && bridge.chain().latency_samples() >= 4095 && input_subnormal && processed
              && subnormal_out == 0,
          "Subnormal input with the 8191-tap EQ: no subnormal arithmetic or output (FTZ/DAZ)");
    check(mode_restored && !DenormalGuard::flushing(mode_before),
          "process() restores the caller's floating-point mode (flush-to-zero only inside)");
}

void test_latency_conversion()
{
    check(ciayn::backend::latency_ns(751, 48000) == 15'645'833
              && ciayn::backend::latency_ns(0, 48000) == 0
              && ciayn::backend::latency_ns(751, 0) == 0
              && ciayn::backend::latency_ns(48000, 48000) == 1'000'000'000
              && ciayn::backend::latency_ns(1503, 96000) == 15'656'250,
          "latency_ns(): 751 samples at 48 kHz = 15,645,833 ns; rate 0 gives 0");
}

} // namespace

int main()
{
    test_presets();
    test_equivalence(Preset::neutral,
                     "neutral: bridge output equals a direct EffectChain run over varying cycles");
    test_equivalence(Preset::demo,
                     "demo: bridge output equals a direct EffectChain run over varying cycles");
    test_channel_mapping();
    test_missing_inputs();
    test_missing_outputs();
    test_not_ready_and_rates();
    test_quiescence_and_stop();
    test_invalid_cycles();
    test_large_quantum();
    test_non_finite();
    test_subnormal_input();
    test_latency_conversion();

    return ciayn::test::finish("CiAYN StereoBridge");
}
