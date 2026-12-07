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
    case SurroundError::delay_invalid:       return "delay invalid";
    case SurroundError::mix_invalid:         return "mix invalid";
    case SurroundError::lp_cutoff_invalid:   return "LP cutoff invalid";
    case SurroundError::lp_cutoff_above_limit:
        return "LP cutoff must be below 0.45 x sample rate";
    }
    return "unknown";
}

SurroundError validate_config(const DifferentialSurroundConfig& config) noexcept
{
    if (!in_range(config.width, Config::min_width, Config::max_width))
        return SurroundError::width_invalid;

    if (!in_range(config.depth, Config::min_depth, Config::max_depth))
        return SurroundError::depth_invalid;

    if (!in_range(config.delay_ms, Config::min_delay_ms, Config::max_delay_ms))
        return SurroundError::delay_invalid;

    if (!in_range(config.mix, Config::min_mix, Config::max_mix))
        return SurroundError::mix_invalid;

    if (config.lp_cutoff_hz != Config::lp_off
        && !in_range(config.lp_cutoff_hz, Config::min_lp_cutoff_hz, Config::max_lp_cutoff_hz))
        return SurroundError::lp_cutoff_invalid;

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
    clear_extended_state();
}

// ---------------------------------------------------------------- v1.1 side path

void DifferentialSurround::clear_extended_state() noexcept
{
    // Bounded: at most 20 ms of frames.
    std::fill(side_ring_.begin(), side_ring_.end(), 0.0);
    ring_pos_ = 0;
    lp_ic1_ = 0.0;
    lp_ic2_ = 0.0;
}

std::uint32_t DifferentialSurround::delay_frames_for(double ms) const noexcept
{
    if (!std::isfinite(ms) || ms <= 0.0 || side_ring_.empty())
        return 0;
    const double frames = std::round(ms * rate_ / 1000.0);
    const auto max = static_cast<double>(side_ring_.size() - 1U);
    return static_cast<std::uint32_t>(std::min(frames, max));
}

double DifferentialSurround::clamp_lp(double hz) const noexcept
{
    const double limit = Config::max_lp_fraction * rate_ * 0.999;
    return std::clamp(hz, Config::min_lp_cutoff_hz, std::min(Config::max_lp_cutoff_hz, limit));
}

void DifferentialSurround::set_lp_cutoff(double hz) noexcept
{
    // TPT (trapezoidal) state-variable filter, Butterworth damping k = sqrt 2.
    const double g = std::tan(std::numbers::pi * hz / rate_);
    constexpr double k = std::numbers::sqrt2;
    lp_a1_ = 1.0 / (1.0 + g * (g + k));
    lp_a2_ = g * lp_a1_;
    lp_a3_ = g * lp_a2_;
}

void DifferentialSurround::start_delay_fade(std::uint32_t frames) noexcept
{
    delay_b_ = frames;
    delay_fade_.set(0.0);
    delay_fade_.start(1.0, extra_ramp_frames_);
    delay_fading_ = true;
    delay_pending_ = -1;
}

void DifferentialSurround::update_extended() noexcept
{
    extended_ = delay_a_ != 0 || delay_fading_ || reverse_ramp_.active() || reverse_ramp_.value() != 1.0
             || mix_ramp_.active() || mix_ramp_.value() != 1.0 || lp_active_;
}

void DifferentialSurround::finish_extended() noexcept
{
    if (delay_fading_ && !delay_fade_.active()) {
        delay_a_ = delay_b_;
        delay_fading_ = false;
        if (delay_pending_ >= 0 && static_cast<std::uint32_t>(delay_pending_) != delay_a_)
            start_delay_fade(static_cast<std::uint32_t>(delay_pending_));
        delay_pending_ = -1;
    }
    if (lp_active_ && !lp_mix_ramp_.active() && lp_mix_ramp_.value() == 0.0) {
        lp_active_ = false;   // faded out: the filter stops
        lp_ic1_ = 0.0;
        lp_ic2_ = 0.0;
    }
    update_extended();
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
    case LiveTarget::surround_extra: {
        if (!is_prepared())
            break;
        if (!extended_)
            clear_extended_state();   // no stale side history from an earlier use
        // Delay: crossfade to the new tap; a change during a fade is queued.
        const std::uint32_t d = delay_frames_for(update.v[0]);
        if (delay_fading_)
            delay_pending_ = d == delay_b_ ? -1 : static_cast<std::int64_t>(d);
        else if (d != delay_a_)
            start_delay_fade(d);
        // Reverse and mix.
        const double r = update.v[1] != 0.0 ? -1.0 : 1.0;
        if (r != reverse_ramp_.target())
            reverse_ramp_.start(r, extra_ramp_frames_);
        const double m = std::isfinite(update.v[2]) ? std::clamp(update.v[2], 0.0, 1.0) : mix_ramp_.target();
        if (m != mix_ramp_.target())
            mix_ramp_.start(m, extra_ramp_frames_);
        // LP: off <-> on crossfades; a cutoff change ramps in the log domain.
        const double hz = update.v[3];
        if (std::isfinite(hz) && hz > 0.0) {
            const double target = std::log(clamp_lp(hz));
            if (!lp_active_) {
                lp_log_ramp_.set(target);
                set_lp_cutoff(std::exp(target));
                lp_ic1_ = 0.0;
                lp_ic2_ = 0.0;
                lp_active_ = true;
            } else if (target != lp_log_ramp_.target()) {
                lp_log_ramp_.start(target, lp_ramp_frames_);
                lp_counter_ = 0;
            }
            lp_mix_ramp_.start(1.0, extra_ramp_frames_);
        } else if (lp_active_) {
            lp_mix_ramp_.start(0.0, extra_ramp_frames_);
        }
        update_extended();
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
    clear_extended_state();
}

std::uint32_t DifferentialSurround::warmup_frames() const noexcept
{
    if (!is_prepared() || (!allpass_active_ && !extended_))
        return 0;
    const double fs = static_cast<double>(prepared_sample_rate());
    const double cap = 0.1 * fs;
    double frames = 0.0;
    if (allpass_active_) {
        double pole = 0.0;
        for (const double c : coefficients_)
            pole = std::max(pole, std::fabs(c));
        frames += pole <= 0.0 ? 1.0 : pole < 1.0 ? std::ceil(std::log(1e-5) / std::log(pole)) : cap;
    }
    if (lp_active_) {
        // Butterworth: envelope exp(-t w0 / sqrt 2); frames to decay to 1e-5.
        const double w0 = 2.0 * std::numbers::pi * std::exp(lp_log_ramp_.value());
        frames += std::ceil(std::log(1e5) * std::numbers::sqrt2 / w0 * fs);
    }
    // The re-armed side delay line holds zeros for the first D frames.
    const double delay = static_cast<double>(std::max(delay_a_, delay_fading_ ? delay_b_ : 0U));
    return static_cast<std::uint32_t>(delay + std::clamp(frames, 1.0, cap));
}

void DifferentialSurround::settle_rt() noexcept
{
    if (width_ramp_.active() || depth_remaining_ != 0) {
        width_ramp_.set(width_ramp_.target());
        width_ = width_ramp_.value();
        if (depth_remaining_ != 0) {
            coefficients_ = coef_target_;
            depth_remaining_ = 0;
        }
    }
    if (delay_fading_) {
        delay_fade_.set(1.0);
        delay_a_ = delay_pending_ >= 0 ? static_cast<std::uint32_t>(delay_pending_) : delay_b_;
        delay_b_ = delay_a_;
        delay_fading_ = false;
        delay_pending_ = -1;
    }
    if (reverse_ramp_.active())
        reverse_ramp_.set(reverse_ramp_.target());
    if (mix_ramp_.active())
        mix_ramp_.set(mix_ramp_.target());
    if (lp_mix_ramp_.active())
        lp_mix_ramp_.set(lp_mix_ramp_.target());
    if (lp_log_ramp_.active()) {
        lp_log_ramp_.set(lp_log_ramp_.target());
        set_lp_cutoff(std::exp(lp_log_ramp_.value()));
    }
    finish_extended();
    finish_ramps();
}

void DifferentialSurround::finish_ramps() noexcept
{
    if (depth_remaining_ == 0 && allpass_active_ && depth_target_ == 0.0) {
        allpass_active_ = false;
        state_.fill(0.0);
    }
    if (!width_ramp_.active() && depth_remaining_ == 0)
        bypass_ = !allpass_active_ && width_ == 1.0 && !extended_;
}

bool DifferentialSurround::on_prepare(std::uint32_t sample_rate,
                                      std::uint32_t /*max_frames*/)
{
    const DifferentialSurroundConfig& config = config_.get();
    last_error_ = validate_config(config);
    if (last_error_ != SurroundError::none)
        return false;

    const double fs = static_cast<double>(sample_rate);
    rate_ = fs;
    if (config.lp_cutoff_hz != Config::lp_off && !(config.lp_cutoff_hz < Config::max_lp_fraction * fs)) {
        last_error_ = SurroundError::lp_cutoff_above_limit;
        return false;
    }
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

    // v1.1 side path: the delay line holds up to max_delay_ms.
    const auto max_delay = static_cast<std::size_t>(std::round(Config::max_delay_ms * fs / 1000.0));
    side_ring_.assign(max_delay + 1U, 0.0);
    extra_ramp_frames_ = ramp_frames(surround_extra_ramp_ms, sample_rate);
    lp_ramp_frames_ = ramp_frames(surround_lp_ramp_ms, sample_rate);
    delay_a_ = delay_frames_for(config.delay_ms);
    delay_b_ = delay_a_;
    delay_fading_ = false;
    delay_pending_ = -1;
    delay_fade_.set(1.0);
    reverse_ramp_.set(config.reverse ? -1.0 : 1.0);
    mix_ramp_.set(config.mix);
    lp_mix_ramp_.set(config.lp_cutoff_hz != Config::lp_off ? 1.0 : 0.0);
    lp_active_ = config.lp_cutoff_hz != Config::lp_off;
    lp_log_ramp_.set(std::log(lp_active_ ? config.lp_cutoff_hz : Config::max_lp_cutoff_hz));
    lp_counter_ = 0;
    if (lp_active_)
        set_lp_cutoff(config.lp_cutoff_hz);
    update_extended();
    bypass_ = !allpass_active_ && width_ == 1.0 && !extended_;

    reset();
    return true;
}

void DifferentialSurround::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    if (bypass_)
        return;

    if (extended_) {
        run_extended(block);   // v1.1 side path (also steps width / depth ramps)
        finish_extended();
        finish_ramps();
    } else if (width_ramp_.active() || depth_remaining_ != 0) {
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

void DifferentialSurround::run_extended(const AudioBlock& block) noexcept
{
    const bool allpass = allpass_active_;
    const bool width_ramping = width_ramp_.active();
    const bool lp = lp_active_;
    const auto size = static_cast<std::uint32_t>(side_ring_.size());
    double width = width_;

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        if (width_ramping)
            width = width_ramp_.next();
        if (depth_remaining_ != 0) {
            if (--depth_remaining_ == 0)
                coefficients_ = coef_target_;
            else
                for (std::size_t k = 0; k < section_count; ++k)
                    coefficients_[k] += coef_step_[k];
        }

        const double left = sanitise(block.left_channel[i]);
        const double right = sanitise(block.right_channel[i]);
        const double mid = 0.5 * (left + right);
        const double dry_side = 0.5 * (left - right);

        // Side delay: write, then read D frames back (D = 0: this frame).
        side_ring_[ring_pos_] = dry_side;
        const auto tap = [&](std::uint32_t d) {
            const std::uint32_t at = ring_pos_ >= d ? ring_pos_ - d : ring_pos_ + size - d;
            return side_ring_[at];
        };
        double side = tap(delay_a_);
        if (delay_fading_) {
            const double t = delay_fade_.next();
            side += t * (tap(delay_b_) - side);
        }
        ring_pos_ = ring_pos_ + 1U == size ? 0U : ring_pos_ + 1U;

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

        if (lp) {
            if (lp_log_ramp_.active()) {
                const double log_hz = lp_log_ramp_.next();
                if (++lp_counter_ >= lp_update_interval || !lp_log_ramp_.active()) {
                    lp_counter_ = 0;
                    set_lp_cutoff(std::exp(log_hz));
                }
            }
            const double v3 = side - lp_ic2_;
            const double v1 = lp_a1_ * lp_ic1_ + lp_a2_ * v3;
            const double v2 = lp_ic2_ + lp_a2_ * lp_ic1_ + lp_a3_ * v3;
            lp_ic1_ = 2.0 * v1 - lp_ic1_;
            lp_ic2_ = 2.0 * v2 - lp_ic2_;
            if (std::fabs(lp_ic1_) < flush_threshold)
                lp_ic1_ = 0.0;
            if (std::fabs(lp_ic2_) < flush_threshold)
                lp_ic2_ = 0.0;
            const double l = lp_mix_ramp_.next();
            side += l * (v2 - side);
        }

        const double wet = reverse_ramp_.next() * width * side;
        const double out_side = dry_side + mix_ramp_.next() * (wet - dry_side);

        block.left_channel[i] = to_float(mid + out_side);
        block.right_channel[i] = to_float(mid - out_side);
    }

    if (width_ramping)
        width_ = width;
}

} // namespace ciayn::dsp
