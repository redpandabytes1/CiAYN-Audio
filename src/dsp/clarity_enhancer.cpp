// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/clarity_enhancer.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace ciayn::dsp {

namespace {

using Config = ClarityConfig;
using Band = ClarityEnhancer::BandPass;
constexpr std::size_t B = ClarityEnhancer::band_count;

bool in_range(double value, double lo, double hi) noexcept
{
    return std::isfinite(value) && value >= lo && value <= hi;
}

double sanitise(float sample) noexcept
{
    return std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
}

float to_float(double value) noexcept
{
    constexpr auto limit = static_cast<double>(std::numeric_limits<float>::max());
    return static_cast<float>(std::clamp(value, -limit, limit));
}

double flush(double value) noexcept
{
    return std::fabs(value) < ClarityEnhancer::flush_threshold ? 0.0 : value;
}

// RBJ constant-0-dB-peak band-pass for edges [lo, hi]:
// centre sqrt(lo hi), Q = centre / (hi - lo).
Band design_band(double lo, double hi, double fs) noexcept
{
    Band band;
    band.centre_hz = std::sqrt(lo * hi);
    band.q = band.centre_hz / (hi - lo);
    const double w0 = 2.0 * std::numbers::pi * band.centre_hz / fs;
    const double alpha = std::sin(w0) / (2.0 * band.q);
    const double a0 = 1.0 + alpha;
    band.b0 = alpha / a0;
    band.a1 = -2.0 * std::cos(w0) / a0;
    band.a2 = (1.0 - alpha) / a0;
    return band;
}

double one_pole_coef(double time_ms, double fs) noexcept
{
    return 1.0 - std::exp(-1.0 / (time_ms / 1000.0 * fs));
}

} // namespace

const char* to_string(ClarityError error) noexcept
{
    switch (error) {
    case ClarityError::none:                return "none";
    case ClarityError::sample_rate_invalid: return "sample rate invalid";
    case ClarityError::intensity_invalid:   return "intensity invalid";
    case ClarityError::presence_invalid:    return "presence boost invalid";
    case ClarityError::detail_invalid:      return "detail boost invalid";
    case ClarityError::sensitivity_invalid: return "masking sensitivity invalid";
    case ClarityError::attack_invalid:      return "attack time invalid";
    case ClarityError::release_invalid:     return "release time invalid";
    }
    return "unknown";
}

ClarityError validate_config(const ClarityConfig& config) noexcept
{
    if (!in_range(config.intensity, Config::min_intensity, Config::max_intensity))
        return ClarityError::intensity_invalid;
    if (!in_range(config.presence_boost_db, Config::min_presence_db, Config::max_presence_db))
        return ClarityError::presence_invalid;
    if (!in_range(config.detail_boost_db, Config::min_detail_db, Config::max_detail_db))
        return ClarityError::detail_invalid;
    if (!in_range(config.masking_sensitivity, Config::min_sensitivity, Config::max_sensitivity))
        return ClarityError::sensitivity_invalid;
    if (!in_range(config.attack_ms, Config::min_attack_ms, Config::max_attack_ms))
        return ClarityError::attack_invalid;
    if (!in_range(config.release_ms, Config::min_release_ms, Config::max_release_ms))
        return ClarityError::release_invalid;
    return ClarityError::none;
}

ClarityEnhancer::ClarityEnhancer(ClarityConfig config) noexcept
    : config_(config)
    , last_error_(validate_config(config))
{
}

ClarityError ClarityEnhancer::set_config(const ClarityConfig& config) noexcept
{
    last_error_ = validate_config(config);
    if (last_error_ == ClarityError::none)
        config_.set(config);
    return last_error_;
}

double ClarityEnhancer::boost_max_for(double intensity, double boost_db) noexcept
{
    return intensity * (std::pow(10.0, boost_db / 20.0) - 1.0);
}

double ClarityEnhancer::threshold_for(double sensitivity) noexcept
{
    return threshold_base_db - threshold_slope_db * sensitivity;
}

double ClarityEnhancer::time_coef_for(double time_ms, std::uint32_t sample_rate) noexcept
{
    return one_pole_coef(time_ms, static_cast<double>(sample_rate));
}

void ClarityEnhancer::apply_live(const LiveUpdate& update) noexcept
{
    switch (update.target) {
    case LiveTarget::clarity_boosts:
        if (bypass_) {
            // The detector and filters were frozen while bypassed: re-arm.
            clear_state();
            bypass_ = false;
        }
        presence_ramp_.start(update.v[0], boost_ramp_frames_);
        detail_ramp_.start(update.v[1], boost_ramp_frames_);
        if (!ramping()) {
            presence_max_ = presence_ramp_.value();
            detail_max_ = detail_ramp_.value();
            bypass_ = presence_max_ == 0.0 && detail_max_ == 0.0;
        }
        break;
    case LiveTarget::clarity_detector:
        threshold_db_ = update.v[0];
        attack_coef_ = update.v[1];
        release_coef_ = update.v[2];
        break;
    default:
        break;
    }
}

void ClarityEnhancer::clear_state() noexcept
{
    for (auto& channel : state_)
        for (auto& band : channel)
            band.fill(0.0);
    energy_.fill(0.0);
    control_.fill(0.0);
    masking_db_.fill(0.0);
}

void ClarityEnhancer::rearm_rt() noexcept
{
    clear_state();
}

void ClarityEnhancer::settle_rt() noexcept
{
    if (!ramping())
        return;
    presence_ramp_.set(presence_ramp_.target());
    detail_ramp_.set(detail_ramp_.target());
    presence_max_ = presence_ramp_.value();
    detail_max_ = detail_ramp_.value();
    bypass_ = presence_max_ == 0.0 && detail_max_ == 0.0;
}

void ClarityEnhancer::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    for (auto& channel : state_)
        for (auto& band : channel)
            band.fill(0.0);
    energy_.fill(0.0);
    control_.fill(0.0);
    masking_db_.fill(0.0);
}

bool ClarityEnhancer::on_prepare(std::uint32_t sample_rate,
                                 std::uint32_t /*max_frames*/)
{
    const ClarityConfig& config = config_.get();
    last_error_ = validate_config(config);
    if (last_error_ != ClarityError::none)
        return false;

    if (sample_rate < Config::min_sample_rate || sample_rate > Config::max_sample_rate) {
        last_error_ = ClarityError::sample_rate_invalid;
        return false;
    }

    const double fs = static_cast<double>(sample_rate);
    const double detail_upper = std::min(detail_hi_hz, max_edge_fraction * fs);

    bands_[low_band] = design_band(low_lo_hz, low_hi_hz, fs);
    bands_[presence_band] = design_band(presence_lo_hz, presence_hi_hz, fs);
    bands_[detail_band] = design_band(detail_lo_hz, detail_upper, fs);
    detail_upper_hz_ = detail_upper;

    threshold_db_ = threshold_for(config.masking_sensitivity);
    energy_coef_ = one_pole_coef(energy_time_ms, fs);
    attack_coef_ = time_coef_for(config.attack_ms, sample_rate);
    release_coef_ = time_coef_for(config.release_ms, sample_rate);

    const double intensity = config.intensity;
    presence_max_ = boost_max_for(intensity, config.presence_boost_db);
    detail_max_ = boost_max_for(intensity, config.detail_boost_db);
    bypass_ = presence_max_ == 0.0 && detail_max_ == 0.0;
    presence_ramp_.set(presence_max_);
    detail_ramp_.set(detail_max_);
    boost_ramp_frames_ = ramp_frames(clarity_boost_ramp_ms, sample_rate);

    reset();
    return true;
}

void ClarityEnhancer::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    if (bypass_)
        return;

    if (ramping()) {
        run<true>(block);
        presence_max_ = presence_ramp_.value();
        detail_max_ = detail_ramp_.value();
        if (!ramping() && presence_max_ == 0.0 && detail_max_ == 0.0)
            bypass_ = true;   // entered bypass only after the ramp reached zero
    } else {
        run<false>(block);   // the v1 algorithm, unchanged
    }
}

template <bool Ramped>
void ClarityEnhancer::run(const AudioBlock& block) noexcept
{
    // Local copies: the audio buffers are float* and could alias members.
    const std::array<Band, B> bands = bands_;
    auto state = state_;
    auto energy = energy_;
    auto control = control_;
    auto masking = masking_db_;
    const double beta = energy_coef_;
    const double attack = attack_coef_;
    const double release = release_coef_;
    const double theta = threshold_db_;
    double presence_max = presence_max_;
    double detail_max = detail_max_;

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        const std::array<double, 2> x{sanitise(block.left_channel[i]),
                                      sanitise(block.right_channel[i])};

        // Band-pass outputs u[channel][band] (TDF-II, b1 = 0, b2 = -b0).
        std::array<std::array<double, B>, 2> u{};
        for (std::size_t ch = 0; ch < 2; ++ch) {
            for (std::size_t b = 0; b < B; ++b) {
                const Band& f = bands[b];
                auto& s = state[ch][b];
                const double y = f.b0 * x[ch] + s[0];
                s[0] = flush(s[1] - f.a1 * y);
                s[1] = flush(-f.b0 * x[ch] - f.a2 * y);
                u[ch][b] = y;
            }
        }

        // Stereo-linked band energies.
        for (std::size_t b = 0; b < B; ++b) {
            const double p = 0.5 * (u[0][b] * u[0][b] + u[1][b] * u[1][b]);
            energy[b] = flush(energy[b] + beta * (p - energy[b]));
        }

        // Masking ratios -> targets -> attack/release controls.
        for (std::size_t k = 0; k < 2; ++k) {
            const double upper = energy[k + 1U];
            masking[k] = 10.0 * std::log10((energy[low_band] + energy_floor)
                                           / (upper + energy_floor));
            const double target = std::clamp((masking[k] - theta) / span_db, 0.0, 1.0);
            const double coef = target > control[k] ? attack : release;
            control[k] += coef * (target - control[k]);
        }

        if constexpr (Ramped) {
            presence_max = presence_ramp_.next();
            detail_max = detail_ramp_.next();
        }

        const double g_presence = presence_max * control[0];
        const double g_detail = detail_max * control[1];

        block.left_channel[i] = to_float(
            x[0] + g_presence * u[0][presence_band] + g_detail * u[0][detail_band]);
        block.right_channel[i] = to_float(
            x[1] + g_presence * u[1][presence_band] + g_detail * u[1][detail_band]);
    }

    state_ = state;
    energy_ = energy;
    control_ = control;
    masking_db_ = masking;
}

} // namespace ciayn::dsp
