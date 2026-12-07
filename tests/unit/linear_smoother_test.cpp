// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/linear_smoother.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>

namespace {

using ciayn::dsp::LinearSmoother;
using ciayn::test::check;

// Deterministic configuration: 1000 Hz * 10 ms = 10-sample ramps.
constexpr std::uint32_t kRate = 1000;
constexpr double kRampSeconds = 0.010;
constexpr std::uint32_t kRampSamples = 10;

constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

bool near(float a, float b) noexcept
{
    return std::fabs(a - b) <= 1.0e-5F;
}

void test_lock_free()
{
    LinearSmoother smoother;
    const bool lock_free = smoother.is_lock_free();

    std::cout << "[INFO] std::atomic<float> lock-free at runtime: "
              << (lock_free ? "yes" : "no") << '\n';

    check(lock_free, "Atomic target is lock-free on this platform");
}

void test_prepare()
{
    LinearSmoother smoother;

    check(!smoother.is_prepared() && smoother.ramp_samples() == 1,
          "Smoother starts unprepared with one-sample ramp");

    check(smoother.prepare(kRate, kRampSeconds)
              && smoother.is_prepared()
              && smoother.ramp_samples() == kRampSamples,
          "Valid preparation computes ramp length");

    check(smoother.prepare(kRate, 0.0) && smoother.ramp_samples() == 1,
          "Zero-length ramp prepared as one sample");

    check(smoother.prepare(48000, 0.0204)
              && smoother.ramp_samples() == 979,
          "Ramp length rounded to nearest sample");
}

void test_invalid_prepare()
{
    LinearSmoother smoother;

    const auto rejected = [&smoother](std::uint32_t rate, double seconds) {
        if (!smoother.prepare(kRate, kRampSeconds))
            return false;   // re-arm so rejection is observable
        return !smoother.prepare(rate, seconds)
            && !smoother.is_prepared()
            && smoother.ramp_samples() == 1;
    };

    check(rejected(0, kRampSeconds),
          "Zero sample rate rejected");
    check(rejected(kRate, -0.001),
          "Negative ramp duration rejected");
    check(rejected(kRate, std::numeric_limits<double>::quiet_NaN()),
          "NaN ramp duration rejected");
    check(rejected(kRate, std::numeric_limits<double>::infinity()),
          "Infinite ramp duration rejected");
    check(rejected(std::numeric_limits<std::uint32_t>::max(), 2.0),
          "Ramp sample count beyond uint32 range rejected");
    check(rejected(kRate, std::numeric_limits<double>::max()),
          "Non-finite computed sample count rejected");
}

void test_reset()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(kRate, kRampSeconds));

    check(smoother.reset(0.25F)
              && smoother.current_value() == 0.25F
              && smoother.target_value() == 0.25F
              && !smoother.is_ramping(),
          "Reset sets current value and target without ramp");

    check(smoother.next_value() == 0.25F && !smoother.is_ramping(),
          "Value holds after reset");

    check(!smoother.reset(kNaN) && !smoother.reset(kInf)
              && !smoother.reset(-kInf)
              && smoother.current_value() == 0.25F
              && smoother.target_value() == 0.25F,
          "Non-finite reset rejected without side effects");
}

void test_ramp_reaches_target()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(kRate, kRampSeconds));
    static_cast<void>(smoother.reset(0.0F));
    static_cast<void>(smoother.set_target(1.0F));

    std::array<float, kRampSamples> values{};
    for (auto& v : values)
        v = smoother.next_value();

    bool linear = true;
    for (std::uint32_t k = 0; k < kRampSamples; ++k) {
        const float expected =
            static_cast<float>(k + 1) / static_cast<float>(kRampSamples);
        linear = linear && near(values[k], expected);
    }

    check(linear, "Ramp follows linear trajectory");

    check(values.back() == 1.0F && !smoother.is_ramping(),
          "Ramp reaches target exactly after ramp length");

    bool holds = true;
    for (int i = 0; i < 5; ++i)
        holds = holds && smoother.next_value() == 1.0F;

    check(holds, "Value holds at target after ramp");
}

void test_no_overshoot()
{
    LinearSmoother smoother;

    // Awkward values: 7-sample ramp towards 1/3 and back below zero.
    static_cast<void>(smoother.prepare(700, kRampSeconds));
    static_cast<void>(smoother.reset(0.0F));

    const float up = 1.0F / 3.0F;
    static_cast<void>(smoother.set_target(up));

    bool ok_up = true;
    float previous = 0.0F;
    for (std::uint32_t k = 0; k < smoother.ramp_samples(); ++k) {
        const float v = smoother.next_value();
        ok_up = ok_up && v <= up && v >= previous;
        previous = v;
    }

    check(ok_up && previous == up,
          "Rising ramp monotonic, no overshoot, exact end");

    const float down = -0.7F;
    static_cast<void>(smoother.set_target(down));

    bool ok_down = true;
    for (std::uint32_t k = 0; k < smoother.ramp_samples(); ++k) {
        const float v = smoother.next_value();
        ok_down = ok_down && v >= down && v <= previous;
        previous = v;
    }

    check(ok_down && previous == down,
          "Falling ramp monotonic, no overshoot, exact end");
}

void test_retarget_during_ramp()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(kRate, kRampSeconds));
    static_cast<void>(smoother.reset(0.0F));
    static_cast<void>(smoother.set_target(1.0F));

    for (int i = 0; i < 5; ++i)
        static_cast<void>(smoother.next_value());

    const float midpoint = smoother.current_value();
    check(near(midpoint, 0.5F) && smoother.is_ramping(),
          "Ramp halfway after half the ramp length");

    static_cast<void>(smoother.set_target(0.0F));

    const float first = smoother.next_value();
    check(near(first, 0.45F),
          "New ramp starts from current value (no jump)");

    bool ok = true;
    float previous = first;
    for (std::uint32_t k = 1; k < kRampSamples; ++k) {
        const float v = smoother.next_value();
        ok = ok && v <= previous && v >= 0.0F;
        previous = v;
    }

    check(ok && previous == 0.0F && !smoother.is_ramping(),
          "Retargeted ramp reaches new target in full ramp length");
}

void test_invalid_targets()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(kRate, kRampSeconds));
    static_cast<void>(smoother.reset(0.5F));

    check(!smoother.set_target(kNaN)
              && !smoother.set_target(kInf)
              && !smoother.set_target(-kInf)
              && smoother.target_value() == 0.5F,
          "Non-finite targets rejected, target unchanged");

    check(smoother.next_value() == 0.5F && !smoother.is_ramping(),
          "Rejected targets do not start a ramp");

    check(smoother.set_target(-2.0F) && smoother.target_value() == -2.0F,
          "Finite negative target accepted (smoother is range-agnostic)");
}

void test_zero_length_ramp()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(kRate, 0.0));
    static_cast<void>(smoother.reset(0.0F));
    static_cast<void>(smoother.set_target(0.8F));

    check(smoother.next_value() == 0.8F && !smoother.is_ramping(),
          "Zero-length ramp jumps on next sample");
}

void test_extreme_values()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(kRate, kRampSeconds));

    const float big = std::numeric_limits<float>::max();
    static_cast<void>(smoother.reset(-big));
    static_cast<void>(smoother.set_target(big));

    bool finite = true;
    float v = 0.0F;
    for (std::uint32_t k = 0; k < kRampSamples; ++k) {
        v = smoother.next_value();
        finite = finite && std::isfinite(v);
    }

    check(finite && v == big,
          "Full-range ramp stays finite and reaches target");
}

// Deterministic pseudo-random sequence of targets and segment lengths,
// including retargets mid-ramp. Every value must stay between the value
// at the time of the change and the new target, and a full ramp must
// end exactly on the target.
void test_randomised_sequence()
{
    LinearSmoother smoother;
    static_cast<void>(smoother.prepare(700, kRampSeconds));  // 7 samples
    static_cast<void>(smoother.reset(0.0F));

    std::uint32_t state = 12345U;
    const auto next_random = [&state]() {
        state = state * 1664525U + 1013904223U;
        return state >> 8;
    };

    bool bounded = true;
    bool exact_end = true;

    for (int segment = 0; segment < 2000; ++segment) {
        const float start = smoother.current_value();
        const float target =
            static_cast<float>(next_random() % 20001U) / 1000.0F - 10.0F;
        const std::uint32_t length = 1U + next_random() % 12U;

        static_cast<void>(smoother.set_target(target));

        const float lo = std::min(start, target);
        const float hi = std::max(start, target);

        for (std::uint32_t k = 0; k < length; ++k) {
            const float v = smoother.next_value();
            bounded = bounded && v >= lo && v <= hi;

            if (k + 1 == smoother.ramp_samples())
                exact_end = exact_end && v == target;
        }
    }

    check(bounded, "Randomised retargets never leave ramp bounds");
    check(exact_end, "Randomised complete ramps end exactly on target");
}

} // namespace

int main()
{
    test_lock_free();
    test_prepare();
    test_invalid_prepare();
    test_reset();
    test_ramp_reaches_target();
    test_no_overshoot();
    test_retarget_during_ramp();
    test_invalid_targets();
    test_zero_length_ramp();
    test_extreme_values();
    test_randomised_sequence();

    return ciayn::test::finish("CiAYN LinearSmoother");
}
