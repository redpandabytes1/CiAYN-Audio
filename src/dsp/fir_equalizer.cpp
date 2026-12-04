#include <ciayn/dsp/fir_equalizer.hpp>

#include <algorithm>
#include <utility>

namespace ciayn::dsp {

FirEqualizer::FirEqualizer(FirEqualizerConfig config)
    : config_(std::move(config))
    , last_error_(validate_config(config_))
{
}

FirEqError FirEqualizer::set_config(FirEqualizerConfig config)
{
    last_error_ = validate_config(config);

    if (last_error_ == FirEqError::none)
        config_ = std::move(config);

    return last_error_;
}

void FirEqualizer::reset() noexcept
{
    for (Channel* channel : {&left_, &right_}) {
        std::fill(channel->history.begin(), channel->history.end(), 0.0F);
        channel->pos = 0;
    }
}

std::uint32_t FirEqualizer::latency_samples() const noexcept
{
    if (!is_prepared() || coefficients_.empty())
        return 0;

    return static_cast<std::uint32_t>((coefficients_.size() - 1U) / 2U);
}

std::span<const float> FirEqualizer::coefficients() const noexcept
{
    if (!is_prepared())
        return {};

    return coefficients_;
}

ResponseReport FirEqualizer::measure_response(std::size_t num_points) const
{
    if (!is_prepared())
        return {};

    return dsp::measure_response(active_bands_, coefficients_,
                                 prepared_sample_rate(), num_points);
}

bool FirEqualizer::on_prepare(std::uint32_t sample_rate,
                              std::uint32_t /*max_frames*/)
{
    // Build the complete new state first; commit only on success, so an
    // error (or std::bad_alloc) never leaves half-replaced state.
    std::vector<float> coefficients;
    last_error_ = design_fir_equalizer(config_, sample_rate, coefficients);

    if (last_error_ != FirEqError::none)
        return false;

    const std::size_t history_size = 2U * coefficients.size();

    std::vector<float> left_history(history_size, 0.0F);
    std::vector<float> right_history(history_size, 0.0F);
    std::vector<EqBand> bands = config_.bands;

    coefficients_ = std::move(coefficients);
    active_bands_ = std::move(bands);
    left_.history = std::move(left_history);
    right_.history = std::move(right_history);
    left_.pos = 0;
    right_.pos = 0;

    return true;
}

void FirEqualizer::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        block.left_channel[i] = filter_sample(left_, block.left_channel[i]);
        block.right_channel[i] = filter_sample(right_, block.right_channel[i]);
    }
}

float FirEqualizer::filter_sample(Channel& channel, float input) const noexcept
{
    const auto taps = static_cast<std::uint32_t>(coefficients_.size());
    const std::uint32_t centre = (taps - 1U) / 2U;

    channel.pos = (channel.pos == 0 ? taps : channel.pos) - 1U;

    float* history = channel.history.data();
    history[channel.pos] = input;
    history[channel.pos + taps] = input;

    // x[k] = input delayed by k samples, k = 0 .. taps-1.
    const float* x = history + channel.pos;
    const float* h = coefficients_.data();

    // Symmetric folding: h[k] == h[taps-1-k], so
    //   y = h[M] x[M] + sum_{k<M} h[k] (x[k] + x[taps-1-k]).
    // Four independent accumulators keep the order deterministic (and
    // identical for any block size) while shortening the dependency chain.
    float acc0 = 0.0F;
    float acc1 = 0.0F;
    float acc2 = 0.0F;
    float acc3 = 0.0F;

    const float* x_rev = x + (taps - 1U);
    std::uint32_t k = 0;

    for (; k + 4U <= centre; k += 4U) {
        acc0 += h[k]      * (x[k]      + *(x_rev - k));
        acc1 += h[k + 1U] * (x[k + 1U] + *(x_rev - k - 1U));
        acc2 += h[k + 2U] * (x[k + 2U] + *(x_rev - k - 2U));
        acc3 += h[k + 3U] * (x[k + 3U] + *(x_rev - k - 3U));
    }

    for (; k < centre; ++k)
        acc0 += h[k] * (x[k] + *(x_rev - k));

    return h[centre] * x[centre] + ((acc0 + acc1) + (acc2 + acc3));
}

} // namespace ciayn::dsp
