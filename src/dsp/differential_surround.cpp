// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/differential_surround.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace ciayn::dsp {

namespace {

using Config = DifferentialSurroundConfig;

bool in_range(double value, double lo, double hi) noexcept
{
    return std::isfinite(value) && value >= lo && value <= hi;
}

double sanitise(float sample) noexcept
{
    return std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
}

// Saturate to the finite float range before narrowing, so the output is
// always finite (only reachable for inputs near FLT_MAX).
float to_float(double value) noexcept
{
    constexpr auto limit = static_cast<double>(std::numeric_limits<float>::max());
    return static_cast<float>(std::clamp(value, -limit, limit));
}

} // namespace

const char* to_string(SurroundError error) noexcept
{
    switch (error) {
    case SurroundError::none:                return "none";
    case SurroundError::sample_rate_invalid: return "sample rate invalid";
    case SurroundError::width_invalid:       return "width invalid";
    case SurroundError::depth_invalid:       return "depth invalid";
    }
    return "unknown";
}

SurroundError validate_config(const DifferentialSurroundConfig& config) noexcept
{
    if (!in_range(config.width, Config::min_width, Config::max_width))
        return SurroundError::width_invalid;

    if (!in_range(config.depth, Config::min_depth, Config::max_depth))
        return SurroundError::depth_invalid;

    return SurroundError::none;
}

DifferentialSurround::DifferentialSurround(DifferentialSurroundConfig config) noexcept
    : config_(config)
    , last_error_(validate_config(config))
{
}

SurroundError DifferentialSurround::set_config(
    const DifferentialSurroundConfig& config) noexcept
{
    last_error_ = validate_config(config);

    if (last_error_ == SurroundError::none)
        config_.set(config);

    return last_error_;
}

void DifferentialSurround::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    state_.fill(0.0);
}

void DifferentialSurround::coefficients_for(double depth, std::uint32_t sample_rate,
                                            std::array<double, section_count>& coefficients,
                                            std::array<double, section_count>& break_hz) noexcept
{
    const double fs = static_cast<double>(sample_rate);
    const double nyquist = 0.5 * fs;

    for (std::size_t i = 0; i < section_count; ++i) {
        // Full-depth break frequency, log-spaced 150 Hz .. 9 kHz.
        const double t = static_cast<double>(i)
                       / static_cast<double>(section_count - 1U);
        const double full = std::min(
            min_break_hz * std::pow(max_break_hz / min_break_hz, t),
            0.45 * fs);

        // Log interpolation from Nyquist (depth 0) to full (depth 1).
        const double f = nyquist * std::pow(full / nyquist, depth);
        break_hz[i] = f;

        // Bilinear first-order all-pass coefficient for break frequency f.
        const double k = std::tan(std::numbers::pi * f / fs);
        double c = std::isfinite(k) ? (k - 1.0) / (k + 1.0) : 1.0;
        c = std::clamp(c, -max_abs_coefficient, max_abs_coefficient);
        coefficients[i] = c;
    }
}

void DifferentialSurround::apply_live(const LiveUpdate& update) noexcept
{
    switch (update.target) {
    case LiveTarget::surround_width:
        width_ramp_.start(update.v[0], width_ramp_frames_);
        bypass_ = false;
        if (!width_ramp_.active()) {
            width_ = width_ramp_.value();
            finish_ramps();
        }
        break;
    case LiveTarget::surround_depth: {
        const double depth = update.v[0];
        if (!allpass_active_) {
            if (depth == 0.0) {
                depth_target_ = 0.0;
                break;   // stays off
            }
            // Start from the depth-0 (transparent) coefficient set.
            std::array<double, section_count> hz{};
            coefficients_for(0.0, prepared_sample_rate(), coefficients_, hz);
            state_.fill(0.0);
            allpass_active_ = true;
        }
        depth_target_ = depth;
        for (std::size_t k = 0; k < section_count; ++k) {
            coef_target_[k] = update.v[1 + k];
            coef_step_[k] = (coef_target_[k] - coefficients_[k])
                          / static_cast<double>(depth_ramp_frames_);
        }
        depth_remaining_ = depth_ramp_frames_;
        bypass_ = false;
        break;
    }
    default:
        break;
    }
}

void DifferentialSurround::rearm_rt() noexcept
{
    state_.fill(0.0);
}

std::uint32_t DifferentialSurround::warmup_frames() const noexcept
{
    if (!allpass_active_ || !is_prepared())
        return 0;
    double pole = 0.0;
    for (const double c : coefficients_)
        pole = std::max(pole, std::fabs(c));
    const double cap = 0.1 * static_cast<double>(prepared_sample_rate());
    if (pole <= 0.0)
        return 1;
    const double frames = pole < 1.0 ? std::ceil(std::log(1e-5) / std::log(pole)) : cap;
    return static_cast<std::uint32_t>(std::clamp(frames, 1.0, cap));
}

void DifferentialSurround::settle_rt() noexcept
{
    if (!width_ramp_.active() && depth_remaining_ == 0)
        return;
    width_ramp_.set(width_ramp_.target());
    width_ = width_ramp_.value();
    if (depth_remaining_ != 0) {
        coefficients_ = coef_target_;
        depth_remaining_ = 0;
    }
    finish_ramps();
}

void DifferentialSurround::finish_ramps() noexcept
{
    if (depth_remaining_ == 0 && allpass_active_ && depth_target_ == 0.0) {
        allpass_active_ = false;
        state_.fill(0.0);
    }
    if (!width_ramp_.active() && depth_remaining_ == 0)
        bypass_ = !allpass_active_ && width_ == 1.0;
}

bool DifferentialSurround::on_prepare(std::uint32_t sample_rate,
                                      std::uint32_t /*max_frames*/)
{
    const DifferentialSurroundConfig& config = config_.get();
    last_error_ = validate_config(config);
    if (last_error_ != SurroundError::none)
        return false;

    const double depth = config.depth;

    std::array<double, section_count> coefficients{};
    std::array<double, section_count> break_hz{};
    coefficients_for(depth, sample_rate, coefficients, break_hz);

    coefficients_ = coefficients;
    break_hz_ = break_hz;
    width_ = config.width;
    allpass_active_ = depth > 0.0;
    bypass_ = !allpass_active_ && width_ == 1.0;

    width_ramp_.set(width_);
    width_ramp_frames_ = ramp_frames(surround_width_ramp_ms, sample_rate);
    depth_ramp_frames_ = ramp_frames(surround_depth_ramp_ms, sample_rate);
    depth_target_ = depth;
    depth_remaining_ = 0;

    reset();
    return true;
}

void DifferentialSurround::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    if (bypass_)
        return;

    if (width_ramp_.active() || depth_remaining_ != 0) {
        run<true>(block);
        finish_ramps();
    } else {
        run<false>(block);   // the v1 algorithm, unchanged
    }
}

template <bool Ramped>
void DifferentialSurround::run(const AudioBlock& block) noexcept
{
    double width = width_;
    const bool allpass = allpass_active_;

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        if constexpr (Ramped) {
            width = width_ramp_.next();
            if (depth_remaining_ != 0) {
                if (--depth_remaining_ == 0)
                    coefficients_ = coef_target_;
                else
                    for (std::size_t k = 0; k < section_count; ++k)
                        coefficients_[k] += coef_step_[k];
            }
        }

        const double left = sanitise(block.left_channel[i]);
        const double right = sanitise(block.right_channel[i]);

        const double mid = 0.5 * (left + right);
        double side = 0.5 * (left - right);

        if (allpass) {
            for (std::size_t k = 0; k < section_count; ++k) {
                const double c = coefficients_[k];
                const double y = c * side + state_[k];
                double s = side - c * y;

                if (std::fabs(s) < flush_threshold)
                    s = 0.0;

                state_[k] = s;
                side = y;
            }
        }

        side *= width;

        block.left_channel[i] = to_float(mid + side);
        block.right_channel[i] = to_float(mid - side);
    }

    if constexpr (Ramped)
        width_ = width;
}

} // namespace ciayn::dsp
