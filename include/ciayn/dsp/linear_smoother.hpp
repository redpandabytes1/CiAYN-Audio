// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>

namespace ciayn::dsp {

// Linear parameter smoother.
//
// Moves a value linearly from its current position to a target over a
// fixed ramp duration, one step per call to next_value().
//
// Behaviour
// ---------
// - Every target change starts a new ramp from the *current* value and
//   lasts the full ramp duration, including changes made while a
//   previous ramp is still in progress.
// - The last sample of a ramp is exactly the target. Intermediate values
//   are clamped so that floating-point rounding never overshoots it.
// - A ramp duration of 0 seconds means changes take effect on the next
//   sample.
//
// Threading and ownership
// -----------------------
// - set_target() and target_value() may be called from any thread,
//   concurrently with the audio thread. They are lock-free and noexcept.
// - next_value(), current_value() and is_ramping() belong to the audio
//   thread (the single consumer).
// - prepare() and reset() are non-real-time setup operations. They must
//   not run concurrently with next_value().
//
// Atomic guarantees
// -----------------
// The target is the only shared state: a single std::atomic<float>,
// accessed with memory_order_relaxed. Relaxed ordering is sufficient
// because no other memory is published together with the value; the
// audio thread only needs to eventually observe the most recent store.
// When several targets are stored between two next_value() calls, only
// the latest one is used (last writer wins).
//
// std::atomic<float> must be always lock-free on the target platform.
// This is a deliberate real-time requirement: a lock-based atomic could
// block the audio thread. Platforms without lock-free 32-bit float
// atomics are rejected at compile time rather than silently degraded.
// is_lock_free() additionally reports the runtime answer for diagnostics.
class LinearSmoother {
public:
    static_assert(std::atomic<float>::is_always_lock_free,
                  "LinearSmoother requires lock-free std::atomic<float> "
                  "for real-time safety");

    LinearSmoother() noexcept = default;

    // Non-real-time. Configures the ramp duration and cancels any ramp in
    // progress, snapping the current value to the current target.
    // Returns false, leaving the smoother unprepared with a ramp length of
    // one sample, if sample_rate is zero, ramp_seconds is negative or not
    // finite, or the resulting sample count does not fit in uint32_t.
    [[nodiscard]]
    bool prepare(std::uint32_t sample_rate, double ramp_seconds) noexcept
    {
        prepared_ = false;
        ramp_samples_ = 1;
        snap_to_target();

        if (sample_rate == 0
            || !std::isfinite(ramp_seconds)
            || ramp_seconds < 0.0) {
            return false;
        }

        const double samples =
            static_cast<double>(sample_rate) * ramp_seconds;

        // Validate before converting: llround() of a value outside the
        // range of long long, or of a non-finite value, is unspecified.
        constexpr auto max_samples = static_cast<double>(
            std::numeric_limits<std::uint32_t>::max());

        if (!std::isfinite(samples) || samples > max_samples)
            return false;

        // 0 <= samples <= UINT32_MAX, so the rounded result fits.
        const long long rounded = std::llround(samples);

        ramp_samples_ = rounded < 1
            ? 1U
            : static_cast<std::uint32_t>(rounded);

        prepared_ = true;
        return true;
    }

    // Non-real-time. Sets both the current value and the target to value,
    // with no ramp. Returns false, changing nothing, if value is not
    // finite.
    [[nodiscard]]
    bool reset(float value) noexcept
    {
        if (!std::isfinite(value))
            return false;

        target_.store(value, std::memory_order_relaxed);
        current_ = value;
        ramp_target_ = value;
        step_ = 0.0F;
        remaining_ = 0;
        return true;
    }

    // Any thread, lock-free. Returns false, changing nothing, if value is
    // not finite.
    [[nodiscard]]
    bool set_target(float value) noexcept
    {
        if (!std::isfinite(value))
            return false;

        target_.store(value, std::memory_order_relaxed);
        return true;
    }

    // Any thread, lock-free. The most recently stored target.
    [[nodiscard]]
    float target_value() const noexcept
    {
        return target_.load(std::memory_order_relaxed);
    }

    // Audio thread. Advances one sample and returns the smoothed value.
    // No allocation, locks or I/O.
    [[nodiscard]]
    float next_value() noexcept
    {
        const float target = target_.load(std::memory_order_relaxed);

        if (target != ramp_target_) {
            // New target: ramp from wherever we are now. Dividing each
            // term separately avoids overflow of (target - current).
            const auto n = static_cast<float>(ramp_samples_);
            ramp_target_ = target;
            step_ = target / n - current_ / n;
            remaining_ = ramp_samples_;
        }

        if (remaining_ > 0) {
            --remaining_;

            if (remaining_ == 0) {
                current_ = ramp_target_;
            } else {
                current_ += step_;

                const bool overshot = step_ > 0.0F
                    ? current_ > ramp_target_
                    : current_ < ramp_target_;

                if (overshot)
                    current_ = ramp_target_;
            }
        }

        return current_;
    }

    // Audio thread. The value returned by the last next_value() call
    // (or set by reset()/prepare()).
    [[nodiscard]]
    float current_value() const noexcept
    {
        return current_;
    }

    // Audio thread. True while a ramp started by next_value() is still
    // in progress. A target stored but not yet observed does not count.
    [[nodiscard]]
    bool is_ramping() const noexcept
    {
        return remaining_ > 0;
    }

    [[nodiscard]]
    bool is_prepared() const noexcept
    {
        return prepared_;
    }

    // Ramp length in samples (1 when unprepared).
    [[nodiscard]]
    std::uint32_t ramp_samples() const noexcept
    {
        return ramp_samples_;
    }

    // Runtime lock-free report for the running platform (diagnostics).
    [[nodiscard]]
    bool is_lock_free() const noexcept
    {
        return target_.is_lock_free();
    }

private:
    void snap_to_target() noexcept
    {
        current_ = target_.load(std::memory_order_relaxed);
        ramp_target_ = current_;
        step_ = 0.0F;
        remaining_ = 0;
    }

    // Shared between control and audio threads.
    std::atomic<float> target_{0.0F};

    // Audio-thread state.
    float current_{0.0F};
    float ramp_target_{0.0F};
    float step_{0.0F};
    std::uint32_t remaining_{0};

    // Configuration (non-real-time).
    std::uint32_t ramp_samples_{1};
    bool prepared_{false};
};

} // namespace ciayn::dsp
