// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/master_limiter.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace ciayn::dsp {

namespace {

using Config = MasterLimiterConfig;

bool in_range(double value, double lo, double hi) noexcept
{
    return std::isfinite(value) && value >= lo && value <= hi;
}

float sanitise(float sample) noexcept
{
    return std::isfinite(sample) ? sample : 0.0F;
}

// Scaled sample, saturated to the finite float range (only reachable for
// inputs near FLT_MAX with gain > 1), so the detector never sees inf.
float scaled(float sample, double factor) noexcept
{
    constexpr auto limit = static_cast<double>(std::numeric_limits<float>::max());
    return static_cast<float>(std::clamp(static_cast<double>(sample) * factor, -limit, limit));
}

} // namespace

const char* to_string(LimiterError error) noexcept
{
    switch (error) {
    case LimiterError::none:                return "none";
    case LimiterError::sample_rate_invalid: return "sample rate invalid";
    case LimiterError::ceiling_invalid:     return "ceiling invalid";
    case LimiterError::lookahead_invalid:   return "lookahead invalid";
    case LimiterError::release_invalid:     return "release invalid";
    case LimiterError::output_gain_invalid: return "output gain invalid";
    case LimiterError::output_pan_invalid:  return "output pan invalid";
    }
    return "unknown";
}

LimiterError validate_config(const MasterLimiterConfig& config) noexcept
{
    if (!in_range(config.ceiling_db, Config::min_ceiling_db, Config::max_ceiling_db))
        return LimiterError::ceiling_invalid;

    if (!in_range(config.lookahead_ms, Config::min_lookahead_ms, Config::max_lookahead_ms))
        return LimiterError::lookahead_invalid;

    if (!in_range(config.release_ms, Config::min_release_ms, Config::max_release_ms))
        return LimiterError::release_invalid;

    if (!in_range(config.output_gain_db, Config::min_output_gain_db, Config::max_output_gain_db))
        return LimiterError::output_gain_invalid;

    if (!in_range(config.output_pan, Config::min_output_pan, Config::max_output_pan))
        return LimiterError::output_pan_invalid;

    return LimiterError::none;
}

MasterLimiter::MasterLimiter(MasterLimiterConfig config) noexcept
    : config_(config)
    , last_error_(validate_config(config))
{
}

LimiterError MasterLimiter::set_config(const MasterLimiterConfig& config) noexcept
{
    last_error_ = validate_config(config);

    if (last_error_ == LimiterError::none)
        config_.set(config);

    return last_error_;
}

double MasterLimiter::ceiling_linear_for(double ceiling_db) noexcept
{
    return std::pow(10.0, ceiling_db / 20.0);
}

double MasterLimiter::release_alpha_for(double release_ms, std::uint32_t sample_rate) noexcept
{
    const double fs = static_cast<double>(sample_rate);
    return std::exp(-1.0 / (release_ms / 1000.0 * fs));
}

void MasterLimiter::output_factors_for(double gain_db, double pan, double& left, double& right) noexcept
{
    const double g = gain_db == 0.0 ? 1.0 : std::pow(10.0, gain_db / 20.0);
    left = pan > 0.0 ? g * (1.0 - pan) : g;
    right = pan < 0.0 ? g * (1.0 + pan) : g;
}

void MasterLimiter::update_scaled() noexcept
{
    scaled_ = out_left_ramp_.active() || out_right_ramp_.active() || out_left_ramp_.value() != 1.0
           || out_right_ramp_.value() != 1.0;
}

void MasterLimiter::apply_live(const LiveUpdate& update) noexcept
{
    switch (update.target) {
    case LiveTarget::limiter_ceiling:
        ceiling_ramp_.start(update.v[0], ceiling_ramp_frames_);
        if (!ceiling_ramp_.active())
            ceiling_ = ceiling_ramp_.value();
        break;
    case LiveTarget::limiter_release:
        alpha_ = update.v[0];
        break;
    case LiveTarget::limiter_output:
        if (!std::isfinite(update.v[0]) || !std::isfinite(update.v[1]))
            break;
        if (update.v[0] != out_left_ramp_.target())
            out_left_ramp_.start(update.v[0], output_ramp_frames_);
        if (update.v[1] != out_right_ramp_.target())
            out_right_ramp_.start(update.v[1], output_ramp_frames_);
        update_scaled();
        break;
    default:
        break;
    }
}

std::uint32_t MasterLimiter::latency_samples() const noexcept
{
    return is_prepared() ? lookahead_ : 0U;
}

void MasterLimiter::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    std::fill(delay_left_.begin(), delay_left_.end(), 0.0F);
    std::fill(delay_right_.begin(), delay_right_.end(), 0.0F);
    delay_pos_ = 0;

    // Empty window == all-silence history (peak 0, required gain 1).
    window_head_ = 0;
    window_size_ = 0;

    frame_ = 0;
    gain_ = 1.0;
    metered_gain_.store(1.0F, std::memory_order_relaxed);
}

void MasterLimiter::rearm_rt() noexcept
{
    window_head_ = 0;
    window_size_ = 0;
    gain_ = 1.0;
    metered_gain_.store(1.0F, std::memory_order_relaxed);
}

void MasterLimiter::settle_rt() noexcept
{
    if (ceiling_ramp_.active())
        ceiling_ramp_.set(ceiling_ramp_.target());
    ceiling_ = ceiling_ramp_.value();
    if (out_left_ramp_.active())
        out_left_ramp_.set(out_left_ramp_.target());
    if (out_right_ramp_.active())
        out_right_ramp_.set(out_right_ramp_.target());
    update_scaled();
    metered_gain_.store(1.0F, std::memory_order_relaxed);
}

bool MasterLimiter::on_prepare(std::uint32_t sample_rate,
                               std::uint32_t /*max_frames*/)
{
    const MasterLimiterConfig& config = config_.get();
    last_error_ = validate_config(config);
    if (last_error_ != LimiterError::none)
        return false;

    if (sample_rate > Config::max_sample_rate) {
        last_error_ = LimiterError::sample_rate_invalid;
        return false;
    }

    const double fs = static_cast<double>(sample_rate);

    // Bounded: <= 0.02 s * 768 kHz = 15360 frames.
    const auto lookahead = static_cast<std::uint32_t>(
        std::llround(config.lookahead_ms * fs / 1000.0));

    const double ceiling = ceiling_linear_for(config.ceiling_db);
    const double alpha = release_alpha_for(config.release_ms, sample_rate);

    // Build all new storage first; commit only on success.
    std::vector<float> delay_left(lookahead, 0.0F);
    std::vector<float> delay_right(lookahead, 0.0F);
    std::vector<float> window_peak(lookahead + 1U, 0.0F);
    std::vector<std::uint64_t> window_index(lookahead + 1U, 0U);

    delay_left_ = std::move(delay_left);
    delay_right_ = std::move(delay_right);
    window_peak_ = std::move(window_peak);
    window_index_ = std::move(window_index);

    lookahead_ = lookahead;
    ceiling_ = ceiling;
    alpha_ = alpha;
    ceiling_ramp_.set(ceiling);
    ceiling_ramp_frames_ = ramp_frames(limiter_ceiling_ramp_ms, sample_rate);
    double out_left = 1.0;
    double out_right = 1.0;
    output_factors_for(config.output_gain_db, config.output_pan, out_left, out_right);
    out_left_ramp_.set(out_left);
    out_right_ramp_.set(out_right);
    output_ramp_frames_ = ramp_frames(limiter_output_ramp_ms, sample_rate);
    update_scaled();

    reset();
    return true;
}

void MasterLimiter::window_push(float peak) noexcept
{
    const auto capacity = static_cast<std::uint32_t>(window_peak_.size());   // L + 1

    // 1. Expire the front entry if it left the window [frame - L, frame].
    //    Indices in the deque are strictly increasing, so at most one
    //    entry (index == frame - L - 1) can expire per frame.
    if (window_size_ > 0 && window_index_[window_head_] + lookahead_ < frame_) {
        window_head_ = (window_head_ + 1U == capacity) ? 0U : window_head_ + 1U;
        --window_size_;
    }

    // 2. Pop back entries that can never be the maximum again.
    while (window_size_ > 0) {
        std::uint32_t back = window_head_ + window_size_ - 1U;
        if (back >= capacity)
            back -= capacity;

        if (window_peak_[back] > peak)
            break;

        --window_size_;
    }

    // 3. Push. Size <= L + 1 because every stored index is in the window.
    std::uint32_t slot = window_head_ + window_size_;
    if (slot >= capacity)
        slot -= capacity;

    window_peak_[slot] = peak;
    window_index_[slot] = frame_;
    ++window_size_;
}

void MasterLimiter::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    // Output factors both exactly 1 (the default): the v1 path.
    if (scaled_) {
        run<true>(block);
        update_scaled();
    } else {
        run<false>(block);
    }
}

template <bool Scaled>
void MasterLimiter::run(const AudioBlock& block) noexcept
{
    // With no ceiling ramp in progress and Scaled false this is exactly the
    // v1 algorithm.
    const bool ramping = ceiling_ramp_.active();
    double ceiling = ceiling_;
    const double alpha = alpha_;
    const std::uint32_t lookahead = lookahead_;

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        if (ramping)
            ceiling = ceiling_ramp_.next();   // instantaneous ceiling c[n]

        // 1. Sanitised (v1.1: scaled) linked peak. The detector and the
        //    delay line see the same scaled samples, so the ceiling bounds
        //    the output gain and balance too.
        float left = sanitise(block.left_channel[i]);
        float right = sanitise(block.right_channel[i]);
        if constexpr (Scaled) {
            left = scaled(left, out_left_ramp_.next());
            right = scaled(right, out_right_ramp_.next());
        }
        const float peak = std::max(std::fabs(left), std::fabs(right));

        // 2. Maximum over the inclusive window [frame - L, frame].
        window_push(peak);
        const double window_peak =
            static_cast<double>(window_peak_[window_head_]);

        // 3. Required gain; no division unless above the ceiling (c > 0).
        const double required =
            window_peak > ceiling ? ceiling / window_peak : 1.0;

        // 4. Immediate attack, exponential release capped at required.
        if (required < gain_) {
            gain_ = required;
        } else {
            const double candidate = 1.0 - (1.0 - gain_) * alpha;
            gain_ = std::min(candidate, required);
        }

        // 5. Delay by L frames and apply the linked gain.
        float delayed_left = left;
        float delayed_right = right;

        if (lookahead > 0) {
            delayed_left = delay_left_[delay_pos_];
            delayed_right = delay_right_[delay_pos_];
            delay_left_[delay_pos_] = left;
            delay_right_[delay_pos_] = right;
            delay_pos_ = (delay_pos_ + 1U == lookahead) ? 0U : delay_pos_ + 1U;
        }

        block.left_channel[i] =
            static_cast<float>(static_cast<double>(delayed_left) * gain_);
        block.right_channel[i] =
            static_cast<float>(static_cast<double>(delayed_right) * gain_);

        ++frame_;
    }

    if (ramping)
        ceiling_ = ceiling_ramp_.value();

    metered_gain_.store(static_cast<float>(gain_), std::memory_order_relaxed);
}

} // namespace ciayn::dsp
