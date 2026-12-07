// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/fir_equalizer.hpp>

#include <ciayn/dsp/param_ramp.hpp>

#include <algorithm>
#include <utility>

namespace ciayn::dsp {

namespace {

constexpr std::memory_order acq = std::memory_order_acquire;
constexpr std::memory_order rel = std::memory_order_release;

} // namespace

FirEqualizer::FirEqualizer(FirEqualizerConfig config)
    : last_error_(validate_config(config))
{
    config_.set(std::move(config));
}

FirEqError FirEqualizer::set_config(FirEqualizerConfig config)
{
    last_error_ = validate_config(config);

    if (last_error_ == FirEqError::none)
        config_.set(std::move(config));

    return last_error_;
}

void FirEqualizer::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    for (Channel* channel : {&left_, &right_}) {
        std::fill(channel->history.begin(), channel->history.end(), 0.0F);
        channel->pos = 0;
    }
    if (fading_ >= 0) {
        slots_[static_cast<std::size_t>(fading_)].state.store(SlotState::retired, rel);
        fading_ = -1;
    }
}

std::uint32_t FirEqualizer::latency_samples() const noexcept
{
    if (!is_prepared() || taps_ == 0)
        return 0;

    return (taps_ - 1U) / 2U;
}

std::span<const float> FirEqualizer::coefficients() const noexcept
{
    if (!is_prepared())
        return {};

    return slots_[static_cast<std::size_t>(active_slot())].coefficients;
}

ResponseReport FirEqualizer::measure_response(std::size_t num_points) const
{
    if (!is_prepared())
        return {};

    const Slot& slot = slots_[static_cast<std::size_t>(active_slot())];
    return dsp::measure_response(slot.design.bands, slot.coefficients,
                                 prepared_sample_rate(), num_points);
}

bool FirEqualizer::on_prepare(std::uint32_t sample_rate,
                              std::uint32_t /*max_frames*/)
{
    // Build the complete new state first; commit only on success, so an
    // error (or std::bad_alloc) never leaves half-replaced state.
    const FirEqualizerConfig& config = config_.get();
    std::vector<float> coefficients;
    last_error_ = design_fir_equalizer(config, sample_rate, coefficients);

    if (last_error_ != FirEqError::none)
        return false;

    const std::size_t taps = coefficients.size();
    const std::size_t history_size = 2U * taps;

    std::vector<float> left_history(history_size, 0.0F);
    std::vector<float> right_history(history_size, 0.0F);
    std::array<std::vector<float>, slot_count> slot_coefficients;
    std::array<FirEqualizerConfig, slot_count> designs;
    for (int s = 0; s < slot_count; ++s) {
        const auto i = static_cast<std::size_t>(s);
        slot_coefficients[i] = s == 0 ? coefficients : std::vector<float>(taps, 0.0F);
        designs[i] = config;
        designs[i].bands.reserve(FirEqualizerConfig::max_bands);
    }

    // Commit (no throwing operations below).
    for (int s = 0; s < slot_count; ++s) {
        const auto i = static_cast<std::size_t>(s);
        Slot& slot = slots_[i];
        slot.coefficients = std::move(slot_coefficients[i]);
        slot.design = std::move(designs[i]);
        slot.generation = s == 0 ? slot.generation + 1U : slot.generation;
        slot.state.store(s == 0 ? SlotState::active : SlotState::free, rel);
    }
    taps_ = static_cast<std::uint32_t>(taps);
    active_ = 0;
    fading_ = -1;
    fade_pos_ = 0;
    fade_frames_ = ramp_frames(eq_crossfade_ms, sample_rate);
    active_pub_.store(0, rel);
    left_.history = std::move(left_history);
    right_.history = std::move(right_history);
    left_.pos = 0;
    right_.pos = 0;

    return true;
}

// ---- control-side slot transitions --------------------------------------

int FirEqualizer::find_free_slot() noexcept
{
    for (Slot& slot : slots_) {
        SlotState expected = SlotState::retired;
        if (slot.state.load(acq) == SlotState::retired)
            slot.state.compare_exchange_strong(expected, SlotState::free, std::memory_order_acq_rel);
    }
    for (int s = 0; s < slot_count; ++s)
        if (slots_[static_cast<std::size_t>(s)].state.load(acq) == SlotState::free)
            return s;
    return -1;
}

bool FirEqualizer::fill_slot(int s, std::span<const float> coefficients,
                             const FirEqualizerConfig& design) noexcept
{
    if (s < 0 || s >= slot_count) {
        ++illegal_writes_;
        return false;
    }
    Slot& slot = slots_[static_cast<std::size_t>(s)];
    if (slot.state.load(acq) != SlotState::free || coefficients.size() != slot.coefficients.size()
        || design.bands.size() > FirEqualizerConfig::max_bands) {
        ++illegal_writes_;
        return false;
    }
    std::copy(coefficients.begin(), coefficients.end(), slot.coefficients.begin());
    slot.design.tap_count = design.tap_count;
    slot.design.kaiser_beta = design.kaiser_beta;
    slot.design.bands.assign(design.bands.begin(), design.bands.end());   // within capacity
    ++slot.generation;
    ++slot_fills_;
    slot.state.store(SlotState::ready, rel);
    return true;
}

void FirEqualizer::release_slot(int s) noexcept
{
    if (s < 0 || s >= slot_count)
        return;
    Slot& slot = slots_[static_cast<std::size_t>(s)];
    if (slot.state.load(acq) == SlotState::ready)
        slot.state.store(SlotState::free, rel);
}

bool FirEqualizer::can_publish() const noexcept
{
    for (const Slot& slot : slots_) {
        const SlotState st = slot.state.load(acq);
        if (st == SlotState::published || st == SlotState::fading_out)
            return false;
    }
    return true;
}

std::uint32_t FirEqualizer::publish_slot(int s) noexcept
{
    Slot& slot = slots_[static_cast<std::size_t>(s)];
    slot.state.store(SlotState::published, rel);
    return slot.generation;
}

void FirEqualizer::unpublish_slot(int s) noexcept
{
    Slot& slot = slots_[static_cast<std::size_t>(s)];
    if (slot.state.load(acq) == SlotState::published)
        slot.state.store(SlotState::ready, rel);
}

FirEqualizer::SlotState FirEqualizer::slot_state(int s) const noexcept
{
    return slots_[static_cast<std::size_t>(s)].state.load(acq);
}

std::uint32_t FirEqualizer::slot_generation(int s) const noexcept
{
    return slots_[static_cast<std::size_t>(s)].generation;
}

// ---- audio thread ---------------------------------------------------------

std::uint32_t FirEqualizer::active_generation() const noexcept
{
    return slots_[static_cast<std::size_t>(active_)].generation;
}

void FirEqualizer::apply_live(const LiveUpdate& update) noexcept
{
    if (update.target != LiveTarget::eq_switch)
        return;
    const int s = static_cast<int>(update.v[0]);
    const auto generation = static_cast<std::uint32_t>(update.v[1]);
    if (s < 0 || s >= slot_count || s == active_) {
        rejected_switches_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Slot& slot = slots_[static_cast<std::size_t>(s)];
    if (slot.state.load(acq) != SlotState::published || slot.generation != generation) {
        rejected_switches_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (fading_ >= 0) {
        // Never happens with one publication at a time; finish the old fade.
        slots_[static_cast<std::size_t>(fading_)].state.store(SlotState::retired, rel);
        fading_ = -1;
    }
    slots_[static_cast<std::size_t>(active_)].state.store(SlotState::fading_out, rel);
    fading_ = active_;
    active_ = s;
    fade_pos_ = 0;
    slot.state.store(SlotState::active, rel);
    active_pub_.store(s, rel);
}

void FirEqualizer::settle_rt() noexcept
{
    if (fading_ >= 0) {
        slots_[static_cast<std::size_t>(fading_)].state.store(SlotState::retired, rel);
        fading_ = -1;
    }
}

void FirEqualizer::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor).
    const float* h = slots_[static_cast<std::size_t>(active_)].coefficients.data();

    if (fading_ < 0) {
        // The v1 algorithm, unchanged.
        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            push(left_, block.left_channel[i]);
            block.left_channel[i] = convolve(left_, h);
            push(right_, block.right_channel[i]);
            block.right_channel[i] = convolve(right_, h);
        }
        return;
    }

    // Linear crossfade from the fading-out to the active coefficients.
    const float* old_h = slots_[static_cast<std::size_t>(fading_)].coefficients.data();
    const auto frames = static_cast<float>(fade_frames_);
    std::uint32_t i = 0;
    for (; i < block.frame_count && fade_pos_ < fade_frames_; ++i) {
        const float t = static_cast<float>(fade_pos_ + 1U) / frames;
        push(left_, block.left_channel[i]);
        const float l_old = convolve(left_, old_h);
        const float l_new = convolve(left_, h);
        push(right_, block.right_channel[i]);
        const float r_old = convolve(right_, old_h);
        const float r_new = convolve(right_, h);
        block.left_channel[i] = l_old + (l_new - l_old) * t;
        block.right_channel[i] = r_old + (r_new - r_old) * t;
        ++fade_pos_;
    }
    if (fade_pos_ >= fade_frames_) {
        slots_[static_cast<std::size_t>(fading_)].state.store(SlotState::retired, rel);
        fading_ = -1;
    }
    for (; i < block.frame_count; ++i) {
        push(left_, block.left_channel[i]);
        block.left_channel[i] = convolve(left_, h);
        push(right_, block.right_channel[i]);
        block.right_channel[i] = convolve(right_, h);
    }
}

void FirEqualizer::push(Channel& channel, float input) const noexcept
{
    const std::uint32_t taps = taps_;
    channel.pos = (channel.pos == 0 ? taps : channel.pos) - 1U;

    float* history = channel.history.data();
    history[channel.pos] = input;
    history[channel.pos + taps] = input;
}

float FirEqualizer::convolve(const Channel& channel, const float* h) const noexcept
{
    const std::uint32_t taps = taps_;
    const std::uint32_t centre = (taps - 1U) / 2U;

    // x[k] = input delayed by k samples, k = 0 .. taps-1.
    const float* x = channel.history.data() + channel.pos;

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
