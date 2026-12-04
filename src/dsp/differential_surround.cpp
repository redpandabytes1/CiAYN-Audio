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
    , last_error_(validate_config(config_))
{
}

SurroundError DifferentialSurround::set_config(
    const DifferentialSurroundConfig& config) noexcept
{
    last_error_ = validate_config(config);

    if (last_error_ == SurroundError::none)
        config_ = config;

    return last_error_;
}

void DifferentialSurround::reset() noexcept
{
    state_.fill(0.0);
}

bool DifferentialSurround::on_prepare(std::uint32_t sample_rate,
                                      std::uint32_t /*max_frames*/)
{
    last_error_ = validate_config(config_);
    if (last_error_ != SurroundError::none)
        return false;

    const double fs = static_cast<double>(sample_rate);
    const double nyquist = 0.5 * fs;
    const double depth = config_.depth;

    std::array<double, section_count> coefficients{};
    std::array<double, section_count> break_hz{};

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

    coefficients_ = coefficients;
    break_hz_ = break_hz;
    width_ = config_.width;
    allpass_active_ = depth > 0.0;
    bypass_ = !allpass_active_ && width_ == 1.0;

    reset();
    return true;
}

void DifferentialSurround::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    if (bypass_)
        return;

    const double width = width_;
    const bool allpass = allpass_active_;

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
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
}

} // namespace ciayn::dsp
