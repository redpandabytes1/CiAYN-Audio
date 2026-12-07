// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/linear_smoother.hpp>

#include <cmath>
#include <cstdint>

namespace ciayn::dsp {

// Smoothed linear gain for planar stereo audio.
//
// A foundational utility, not the Master Limiter: it applies a linear
// amplitude factor (1.0 = unity, 0.0 = silence) with no upper bound and
// no peak control.
//
// - set_gain() may be called from any thread (lock-free, noexcept),
//   before or after prepare() and while audio is running. Negative and
//   non-finite values are rejected.
// - Gain changes are smoothed linearly over the ramp duration given to
//   the constructor (see LinearSmoother).
// - Both channels receive exactly the same gain on every sample.
// - prepare() fails cleanly, leaving the processor unprepared, if the
//   ramp duration is invalid for the sample rate.
// - After prepare(), processing starts at the current target gain
//   without ramping from stale state.
class GainProcessor final : public AudioProcessor {
public:
    static constexpr double default_ramp_seconds = 0.02;

    explicit GainProcessor(
        double ramp_seconds = default_ramp_seconds) noexcept
        : ramp_seconds_(ramp_seconds)
    {
        static_cast<void>(smoother_.reset(1.0F));
    }

    // Any thread, lock-free.
    [[nodiscard]]
    bool set_gain(float gain) noexcept
    {
        if (!std::isfinite(gain) || gain < 0.0F)
            return false;

        return smoother_.set_target(gain);
    }

    // Any thread, lock-free.
    [[nodiscard]]
    float target_gain() const noexcept
    {
        return smoother_.target_value();
    }

    // Runtime lock-free report for the gain parameter.
    [[nodiscard]]
    bool parameters_lock_free() const noexcept
    {
        return smoother_.is_lock_free();
    }

private:
    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t /*max_frames*/) override
    {
        // prepare() also snaps the smoothed value to the current target.
        // The target itself is not rewritten here, so a concurrent
        // set_gain() from a control thread is never lost.
        return smoother_.prepare(sample_rate, ramp_seconds_);
    }

    void do_process(const AudioBlock& block) noexcept override
    {
        // Preconditions are guaranteed by the caller (see AudioProcessor).
        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            const float gain = smoother_.next_value();
            block.left_channel[i] *= gain;
            block.right_channel[i] *= gain;
        }
    }

    double ramp_seconds_;
    LinearSmoother smoother_;
};

} // namespace ciayn::dsp
