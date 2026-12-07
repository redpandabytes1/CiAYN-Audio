// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Linear, double-precision parameter ramp owned by the audio thread.
//
// - start(target, frames) ramps from the current value to target over
//   `frames` samples (0 = jump). Restarting mid-ramp continues from the
//   current value, so there is never a step.
// - next() advances one sample and returns the new value; the final sample
//   lands exactly on target.
// - When idle, value() is exactly the last target (bit-identical to a
//   prepared value), so processors keep their original code path.
// No allocation, no locks; noexcept throughout.

#include <cstdint>

namespace ciayn::dsp {

class ParamRamp {
public:
    // Sets the value with no ramp (prepare / reset).
    void set(double value) noexcept
    {
        current_ = value;
        target_ = value;
        step_ = 0.0;
        remaining_ = 0;
    }

    void start(double target, std::uint32_t frames) noexcept
    {
        target_ = target;
        if (frames == 0 || current_ == target) {
            current_ = target;
            step_ = 0.0;
            remaining_ = 0;
            return;
        }
        step_ = (target - current_) / static_cast<double>(frames);
        remaining_ = frames;
    }

    double next() noexcept
    {
        if (remaining_ != 0) {
            if (--remaining_ == 0)
                current_ = target_;
            else
                current_ += step_;
        }
        return current_;
    }

    // Advances `frames` samples at once (per-block ramps).
    double advance(std::uint32_t frames) noexcept
    {
        if (remaining_ == 0)
            return current_;
        if (frames >= remaining_) {
            remaining_ = 0;
            current_ = target_;
        } else {
            remaining_ -= frames;
            current_ += step_ * static_cast<double>(frames);
        }
        return current_;
    }

    [[nodiscard]] bool active() const noexcept { return remaining_ != 0; }
    [[nodiscard]] double value() const noexcept { return current_; }
    [[nodiscard]] double target() const noexcept { return target_; }
    [[nodiscard]] std::uint32_t remaining() const noexcept { return remaining_; }

private:
    double current_{0.0};
    double target_{0.0};
    double step_{0.0};
    std::uint32_t remaining_{0};
};

// Ramp length in frames for `ms` milliseconds at `sample_rate` (>= 1).
[[nodiscard]]
inline std::uint32_t ramp_frames(double ms, std::uint32_t sample_rate) noexcept
{
    const double f = ms * static_cast<double>(sample_rate) / 1000.0 + 0.5;
    return f < 1.0 ? 1U : static_cast<std::uint32_t>(f);
}

} // namespace ciayn::dsp
