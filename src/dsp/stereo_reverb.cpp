// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/stereo_reverb.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>

namespace ciayn::dsp {

namespace {

using Config = ReverbConfig;
constexpr std::size_t N = StereoReverb::line_count;
constexpr std::size_t K = StereoReverb::tap_count;

// Injection and decoding sign patterns (each vector is used as sigma/sqrt(8),
// so it has unit norm). bL.bR = 0 and cL.cR = 0. Neither injection vector is
// a Hadamard column, so H*bL and H*bR excite disjoint sets of four lines.
constexpr std::array<double, N> inject_left{1, 1, 1, 1, 1, -1, 1, -1};
constexpr std::array<double, N> inject_right{1, 1, -1, -1, 1, -1, -1, 1};
constexpr std::array<double, N> decode_left{1, 1, 1, 1, 1, 1, -1, -1};
constexpr std::array<double, N> decode_right{1, -1, 1, -1, 1, -1, -1, 1};

// Early-reflection signs; taps 2, 5, 8 and 11 read the opposite input.
constexpr std::array<double, K> tap_sign{1, -1, 1, 1, -1, 1, -1, -1, 1, -1, 1, -1};
constexpr double tap_decay = 0.88;

constexpr bool is_cross_tap(std::size_t k) noexcept { return k % 3U == 2U; }

constexpr double inv_sqrt8 = 0.5 / std::numbers::sqrt2;   // 1 / sqrt(8)

bool in_range(double value, double lo, double hi) noexcept
{
    return std::isfinite(value) && value >= lo && value <= hi;
}

double sanitise(float sample) noexcept
{
    return std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
}

double saturate(double value) noexcept
{
    constexpr auto limit = static_cast<double>(std::numeric_limits<float>::max());
    return std::clamp(value, -limit, limit);
}

double flush(double value) noexcept
{
    return std::fabs(value) < StereoReverb::flush_threshold ? 0.0 : value;
}

bool is_prime(std::uint32_t n) noexcept
{
    if (n < 2U)
        return false;
    for (std::uint32_t d = 2; d * d <= n; ++d)
        if (n % d == 0U)
            return false;
    return true;
}

std::uint32_t next_prime(std::uint32_t n) noexcept
{
    while (!is_prime(n))
        ++n;
    return n;
}

std::uint32_t to_frames(double ms, double fs) noexcept
{
    return static_cast<std::uint32_t>(std::llround(ms * fs / 1000.0));
}

} // namespace

const char* to_string(ReverbError error) noexcept
{
    switch (error) {
    case ReverbError::none:                  return "none";
    case ReverbError::sample_rate_invalid:   return "sample rate invalid";
    case ReverbError::room_size_invalid:     return "room size invalid";
    case ReverbError::decay_invalid:         return "decay time invalid";
    case ReverbError::damping_invalid:       return "damping frequency invalid";
    case ReverbError::damping_above_limit:   return "damping frequency above 0.45 x sample rate";
    case ReverbError::pre_delay_invalid:     return "pre-delay invalid";
    case ReverbError::wet_invalid:           return "wet level invalid";
    case ReverbError::dry_invalid:           return "dry level invalid";
    case ReverbError::width_invalid:         return "stereo width invalid";
    case ReverbError::memory_limit_exceeded: return "memory limit exceeded";
    }
    return "unknown";
}

ReverbError validate_config(const ReverbConfig& config) noexcept
{
    if (!in_range(config.room_size, Config::min_room_size, Config::max_room_size))
        return ReverbError::room_size_invalid;
    if (!in_range(config.decay_time_seconds, Config::min_decay_seconds,
                  Config::max_decay_seconds))
        return ReverbError::decay_invalid;
    if (!in_range(config.damping_frequency_hz, Config::min_damping_hz,
                  Config::max_damping_hz))
        return ReverbError::damping_invalid;
    if (!in_range(config.pre_delay_ms, Config::min_pre_delay_ms, Config::max_pre_delay_ms))
        return ReverbError::pre_delay_invalid;
    if (!in_range(config.wet, Config::min_level, Config::max_level))
        return ReverbError::wet_invalid;
    if (!in_range(config.dry, Config::min_dry, Config::max_dry))
        return ReverbError::dry_invalid;
    if (!in_range(config.stereo_width, Config::min_width, Config::max_width))
        return ReverbError::width_invalid;
    return ReverbError::none;
}

StereoReverb::StereoReverb(ReverbConfig config) noexcept
    : config_(config)
    , last_error_(validate_config(config))
{
}

ReverbError StereoReverb::set_config(const ReverbConfig& config) noexcept
{
    last_error_ = validate_config(config);
    if (last_error_ == ReverbError::none)
        config_.set(config);
    return last_error_;
}

std::size_t StereoReverb::memory_bytes() const noexcept
{
    return (lines_.size() + input_left_.size() + input_right_.size()) * sizeof(float);
}

void StereoReverb::feedback_for(const std::array<std::uint32_t, N>& lengths,
                                double decay_seconds, double damping_hz,
                                std::uint32_t sample_rate,
                                std::array<double, N>& gains,
                                std::array<double, N>& damping) noexcept
{
    // Feedback gains (proportional loss) and damping coefficients:
    // |L_i(w_d)| = g_i  ->  a_i = A / (B + sqrt(B^2 - A^2)).
    const double fs = static_cast<double>(sample_rate);
    const double cos_wd = std::cos(2.0 * std::numbers::pi * damping_hz / fs);
    for (std::size_t i = 0; i < N; ++i) {
        const double g = std::pow(10.0, -3.0 * static_cast<double>(lengths[i])
                                            / (fs * decay_seconds));
        const double g2 = g * g;
        const double a_coef = 1.0 - g2;
        const double b_coef = 1.0 - g2 * cos_wd;
        const double root = std::sqrt(std::max(0.0, b_coef * b_coef - a_coef * a_coef));
        gains[i] = g;
        damping[i] = std::clamp(a_coef / (b_coef + root), 0.0, 0.999999);
    }
}

void StereoReverb::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    std::fill(lines_.begin(), lines_.end(), 0.0F);
    std::fill(input_left_.begin(), input_left_.end(), 0.0F);
    std::fill(input_right_.begin(), input_right_.end(), 0.0F);
    line_pos_.fill(0U);
    lowpass_.fill(0.0);
    input_pos_ = 0;
}

bool StereoReverb::on_prepare(std::uint32_t sample_rate,
                              std::uint32_t /*max_frames*/)
{
    const ReverbConfig& config = config_.get();
    last_error_ = validate_config(config);
    if (last_error_ != ReverbError::none)
        return false;

    if (sample_rate < Config::min_sample_rate || sample_rate > Config::max_sample_rate) {
        last_error_ = ReverbError::sample_rate_invalid;
        return false;
    }

    const double fs = static_cast<double>(sample_rate);
    if (!(config.damping_frequency_hz < Config::max_damping_fraction * fs)) {
        last_error_ = ReverbError::damping_above_limit;
        return false;
    }

    const double room = config.room_size;

    // FDN delay lengths: distinct, increasing primes (pairwise coprime).
    std::array<std::uint32_t, N> lengths{};
    std::array<std::size_t, N> offsets{};
    std::size_t line_total = 0;
    std::uint32_t previous = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint32_t target =
            std::max(to_frames(room * base_delays_ms[i], fs), previous + 1U);
        lengths[i] = next_prime(target);
        previous = lengths[i];
        offsets[i] = line_total;
        line_total += lengths[i];
    }

    // Early-reflection taps and pre-delay.
    std::array<std::uint32_t, K> left_taps{};
    std::array<std::uint32_t, K> right_taps{};
    std::uint32_t max_tap = 0;
    for (std::size_t k = 0; k < K; ++k) {
        left_taps[k] = std::max(1U, to_frames(room * left_tap_ms[k], fs));
        right_taps[k] = std::max(1U, to_frames(room * right_tap_ms[k], fs));
        max_tap = std::max({max_tap, left_taps[k], right_taps[k]});
    }
    const std::uint32_t pre_delay = to_frames(config.pre_delay_ms, fs);
    const std::size_t ring_size = std::size_t{pre_delay} + max_tap + 1U;

    const std::size_t bytes = (line_total + 2U * ring_size) * sizeof(float);
    if (bytes > max_memory_bytes) {
        last_error_ = ReverbError::memory_limit_exceeded;
        return false;
    }

    std::array<double, N> gains{};
    std::array<double, N> scaled{};
    std::array<double, N> damping{};
    feedback_for(lengths, config.decay_time_seconds, config.damping_frequency_hz, sample_rate,
                 gains, damping);
    for (std::size_t i = 0; i < N; ++i)
        scaled[i] = gains[i] * inv_sqrt8;

    std::array<double, K> tap_gains{};
    double energy = 0.0;
    for (std::size_t k = 0; k < K; ++k) {
        tap_gains[k] = tap_sign[k] * std::pow(tap_decay, static_cast<double>(k));
        energy += tap_gains[k] * tap_gains[k];
    }
    const double norm = std::sqrt(er_energy / energy);
    for (double& gain : tap_gains)
        gain *= norm;

    // Build all storage first; commit only on success.
    std::vector<float> lines(line_total, 0.0F);
    std::vector<float> input_left(ring_size, 0.0F);
    std::vector<float> input_right(ring_size, 0.0F);

    lines_ = std::move(lines);
    input_left_ = std::move(input_left);
    input_right_ = std::move(input_right);

    delay_lengths_ = lengths;
    line_offsets_ = offsets;
    gains_ = gains;
    scaled_gains_ = scaled;
    damping_ = damping;
    left_taps_ = left_taps;
    right_taps_ = right_taps;
    tap_gains_ = tap_gains;
    pre_delay_ = pre_delay;

    wet_ = config.wet;
    dry_ = config.dry;
    width_ = config.stereo_width;
    bypass_ = wet_ == 0.0 && dry_ == 1.0;
    dry_only_ = wet_ == 0.0;

    wet_ramp_.set(wet_);
    dry_ramp_.set(dry_);
    width_ramp_.set(width_);
    mix_ramp_frames_ = ramp_frames(reverb_mix_ramp_ms, sample_rate);
    decay_ramp_frames_ = ramp_frames(reverb_decay_ramp_ms, sample_rate);
    decay_remaining_ = 0;
    clearing_ = false;
    feed_fade_pending_ = false;
    feed_ramp_.set(1.0);
    pending_wet_ = 0.0;
    clear_pos_ = 0;

    reset();
    return true;
}

void StereoReverb::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    if (bypass_)
        return;

    if (clearing_ || wet_ramp_.active() || dry_ramp_.active() || width_ramp_.active()
        || decay_remaining_ != 0 || feed_ramp_.active()) {
        process_live(block);
        return;
    }

    // The v1 algorithm, unchanged.
    if (dry_only_) {
        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            block.left_channel[i] = static_cast<float>(saturate(dry_ * sanitise(block.left_channel[i])));
            block.right_channel[i] = static_cast<float>(saturate(dry_ * sanitise(block.right_channel[i])));
        }
        return;
    }

    process_frames<false>(block.left_channel, block.right_channel, block.frame_count);
}

void StereoReverb::apply_live(const LiveUpdate& update) noexcept
{
    switch (update.target) {
    case LiveTarget::reverb_mix: {
        const double wet = update.v[0];
        const double dry = update.v[1];
        const double width = update.v[2];
        dry_ramp_.start(dry, mix_ramp_frames_);
        width_ramp_.start(width, mix_ramp_frames_);
        if (dry_only_) {
            // Tail frozen: the wet path is re-armed only after a full clear.
            if (wet > 0.0 && !clearing_) {
                clearing_ = true;
                clear_pos_ = 0;
            }
            pending_wet_ = wet;
        } else {
            wet_ramp_.start(wet, mix_ramp_frames_);
        }
        bypass_ = false;
        update_modes();
        break;
    }
    case LiveTarget::reverb_decay:
        for (std::size_t i = 0; i < N; ++i) {
            gains_to_[i] = update.v[i];
            damping_to_[i] = update.v[N + i];
        }
        if (dry_only_ && !clearing_) {
            set_decay_coefficients(1.0);   // unused until re-armed: take them at once
            decay_remaining_ = 0;
        } else {
            gains_from_ = gains_;
            damping_from_ = damping_;
            decay_remaining_ = decay_ramp_frames_;
        }
        break;
    default:
        break;
    }
}

void StereoReverb::rearm_rt() noexcept
{
    if (clearing_)
        return;   // already re-arming; pending_wet_ is the target
    const double wet = wet_ramp_.target();
    if (dry_only_ || wet == 0.0) {
        // No tail is played: nothing to clear (a later wet request clears).
        return;
    }
    dry_only_ = true;
    wet_ramp_.set(0.0);
    wet_ = 0.0;
    pending_wet_ = wet;
    clearing_ = true;
    clear_pos_ = 0;
    feed_fade_pending_ = true;
    bypass_ = false;
}

void StereoReverb::settle_rt() noexcept
{
    if (wet_ramp_.active()) {
        wet_ramp_.set(wet_ramp_.target());
        wet_ = wet_ramp_.value();
    }
    if (dry_ramp_.active()) {
        dry_ramp_.set(dry_ramp_.target());
        dry_ = dry_ramp_.value();
    }
    if (width_ramp_.active()) {
        width_ramp_.set(width_ramp_.target());
        width_ = width_ramp_.value();
    }
    if (decay_remaining_ != 0) {
        set_decay_coefficients(1.0);
        decay_remaining_ = 0;
    }
    if (feed_ramp_.active())
        feed_ramp_.set(1.0);
    update_modes();
}

void StereoReverb::set_decay_coefficients(double t) noexcept
{
    for (std::size_t i = 0; i < N; ++i) {
        const double g = t >= 1.0 ? gains_to_[i] : gains_from_[i] + (gains_to_[i] - gains_from_[i]) * t;
        const double a = t >= 1.0 ? damping_to_[i]
                                  : damping_from_[i] + (damping_to_[i] - damping_from_[i]) * t;
        gains_[i] = g;
        scaled_gains_[i] = g * inv_sqrt8;
        damping_[i] = a;
    }
}

void StereoReverb::clear_step() noexcept
{
    std::size_t budget = clear_chunk_floats;
    const std::size_t total = lines_.size() + input_left_.size() + input_right_.size();
    while (budget > 0 && clear_pos_ < total) {
        std::size_t pos = clear_pos_;
        std::vector<float>* buffer = &lines_;
        if (pos >= lines_.size()) {
            pos -= lines_.size();
            buffer = &input_left_;
            if (pos >= input_left_.size()) {
                pos -= input_left_.size();
                buffer = &input_right_;
            }
        }
        const std::size_t count = std::min(budget, buffer->size() - pos);
        std::fill_n(buffer->data() + pos, count, 0.0F);
        clear_pos_ += count;
        budget -= count;
    }
    if (clear_pos_ >= total) {
        line_pos_.fill(0U);
        lowpass_.fill(0.0);
        input_pos_ = 0;
        clearing_ = false;
        if (pending_wet_ > 0.0) {
            dry_only_ = false;
            wet_ramp_.set(0.0);
            wet_ = 0.0;
            wet_ramp_.start(pending_wet_, mix_ramp_frames_);
            if (feed_fade_pending_) {
                feed_ramp_.set(0.0);
                feed_ramp_.start(1.0, mix_ramp_frames_);
            }
        }
        feed_fade_pending_ = false;
    }
}

void StereoReverb::update_modes() noexcept
{
    if (clearing_)
        return;
    if (!dry_only_ && !wet_ramp_.active() && wet_ramp_.value() == 0.0)
        dry_only_ = true;   // the tail is frozen from now on
    if (dry_only_ && !dry_ramp_.active() && !width_ramp_.active() && dry_ramp_.value() == 1.0
        && decay_remaining_ == 0)
        bypass_ = true;
}

template <bool Ramped>
void StereoReverb::process_dry(const AudioBlock& block) noexcept
{
    double dry = dry_;
    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        if constexpr (Ramped) {
            dry = dry_ramp_.next();
            width_ = width_ramp_.next();
        }
        block.left_channel[i] = static_cast<float>(saturate(dry * sanitise(block.left_channel[i])));
        block.right_channel[i] = static_cast<float>(saturate(dry * sanitise(block.right_channel[i])));
    }
    dry_ = dry;
}

void StereoReverb::process_live(const AudioBlock& block) noexcept
{
    if (clearing_ || dry_only_) {
        process_dry<true>(block);
        if (decay_remaining_ != 0) {
            set_decay_coefficients(1.0);   // tail unused while dry-only
            decay_remaining_ = 0;
        }
        if (clearing_)
            clear_step();
        update_modes();
        return;
    }

    // Full path in sub-blocks so the decay/damping interpolation advances
    // every decay_step_frames; wet/dry/width ramp per sample.
    for (std::uint32_t offset = 0; offset < block.frame_count; offset += decay_step_frames) {
        const std::uint32_t n = std::min(decay_step_frames, block.frame_count - offset);
        if (decay_remaining_ != 0) {
            decay_remaining_ = decay_remaining_ > n ? decay_remaining_ - n : 0U;
            const double t = 1.0 - static_cast<double>(decay_remaining_)
                                 / static_cast<double>(decay_ramp_frames_);
            set_decay_coefficients(decay_remaining_ == 0 ? 1.0 : t);
        }
        process_frames<true>(block.left_channel + offset, block.right_channel + offset, n);
    }
    update_modes();
}

template <bool Ramped>
void StereoReverb::process_frames(float* left, float* right, std::uint32_t n) noexcept
{
    // Work on local copies of the state: the audio buffers are float* and
    // could alias member storage, which would force reloads every frame.
    const auto ring_size = static_cast<std::uint32_t>(input_left_.size());
    float* const ring_left = input_left_.data();
    float* const ring_right = input_right_.data();
    float* const lines = lines_.data();
    const std::uint32_t pre_delay = pre_delay_;
    double wet = wet_;
    double dry = dry_;
    double width = width_;

    std::array<const float*, K> source_left{};
    std::array<const float*, K> source_right{};
    std::array<std::uint32_t, K> delay_left{};
    std::array<std::uint32_t, K> delay_right{};
    for (std::size_t k = 0; k < K; ++k) {
        const bool cross = is_cross_tap(k);
        source_left[k] = cross ? ring_right : ring_left;
        source_right[k] = cross ? ring_left : ring_right;
        delay_left[k] = pre_delay + left_taps_[k];
        delay_right[k] = pre_delay + right_taps_[k];
    }

    const auto ring_at = [ring_size](const float* ring, std::uint32_t pos,
                                     std::uint32_t delay) noexcept {
        const std::uint32_t index = pos >= delay ? pos - delay : pos + ring_size - delay;
        return static_cast<double>(ring[index]);
    };

    std::array<float*, N> line{};
    for (std::size_t i = 0; i < N; ++i)
        line[i] = lines + line_offsets_[i];

    const std::array<std::uint32_t, N> length = delay_lengths_;
    const std::array<double, N> gain = scaled_gains_;
    const std::array<double, N> coef = damping_;
    const std::array<double, K> tap = tap_gains_;
    std::array<std::uint32_t, N> line_pos = line_pos_;
    std::array<double, N> lowpass = lowpass_;
    std::uint32_t pos = input_pos_;

    for (std::uint32_t frame = 0; frame < n; ++frame) {
        double feed = 1.0;
        if constexpr (Ramped) {
            wet = wet_ramp_.next();
            dry = dry_ramp_.next();
            width = width_ramp_.next();
            feed = feed_ramp_.next();   // 1 except right after a stage re-arm
        }

        const double x_left = sanitise(left[frame]);
        const double x_right = sanitise(right[frame]);

        // Pre-delay / early-reflection ring.
        ring_left[pos] = static_cast<float>(x_left * feed);
        ring_right[pos] = static_cast<float>(x_right * feed);

        const double u_left = ring_at(ring_left, pos, pre_delay);
        const double u_right = ring_at(ring_right, pos, pre_delay);

        double er_left = 0.0;
        double er_right = 0.0;
        for (std::size_t k = 0; k < K; ++k) {
            er_left += tap[k] * ring_at(source_left[k], pos, delay_left[k]);
            er_right += tap[k] * ring_at(source_right[k], pos, delay_right[k]);
        }

        pos = pos + 1U == ring_size ? 0U : pos + 1U;

        // FDN: read, damp, scale.
        std::array<double, N> s{};
        std::array<double, N> d{};
        for (std::size_t i = 0; i < N; ++i) {
            s[i] = static_cast<double>(line[i][line_pos[i]]);
            lowpass[i] = flush((1.0 - coef[i]) * s[i] + coef[i] * lowpass[i]);
            d[i] = gain[i] * lowpass[i];
        }

        // Unnormalised fast Walsh-Hadamard transform (1/sqrt(8) is in g).
        for (std::size_t h = 1; h < N; h *= 2U) {
            for (std::size_t j = 0; j < N; j += 2U * h) {
                for (std::size_t k = j; k < j + h; ++k) {
                    const double p = d[k];
                    const double q = d[k + h];
                    d[k] = p + q;
                    d[k + h] = p - q;
                }
            }
        }

        // Inject, write, decode.
        const double in_l = u_left * inv_sqrt8;
        const double in_r = u_right * inv_sqrt8;
        double late_left = 0.0;
        double late_right = 0.0;
        for (std::size_t i = 0; i < N; ++i) {
            const double w = d[i] + inject_left[i] * in_l + inject_right[i] * in_r;
            line[i][line_pos[i]] = static_cast<float>(flush(saturate(w)));
            line_pos[i] = line_pos[i] + 1U == length[i] ? 0U : line_pos[i] + 1U;

            late_left += decode_left[i] * s[i];
            late_right += decode_right[i] * s[i];
        }
        late_left *= inv_sqrt8;
        late_right *= inv_sqrt8;

        // Wet width (M/S) and mix.
        const double wet_left = er_left + late_left;
        const double wet_right = er_right + late_right;
        const double mid = 0.5 * (wet_left + wet_right);
        const double side = 0.5 * (wet_left - wet_right) * width;

        left[frame] =
            static_cast<float>(saturate(dry * x_left + wet * (mid + side)));
        right[frame] =
            static_cast<float>(saturate(dry * x_right + wet * (mid - side)));
    }

    line_pos_ = line_pos;
    lowpass_ = lowpass;
    input_pos_ = pos;
    if constexpr (Ramped) {
        wet_ = wet;
        dry_ = dry;
        width_ = width;
    }
}

} // namespace ciayn::dsp
