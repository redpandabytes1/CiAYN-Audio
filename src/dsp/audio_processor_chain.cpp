// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_processor_chain.hpp>

#include <algorithm>
#include <cmath>

namespace ciayn::dsp {

const char* to_string(ChainError error) noexcept
{
    switch (error) {
    case ChainError::none:         return "none";
    case ChainError::stage_failed: return "stage preparation failed";
    }
    return "unknown";
}

const char* to_string(StageState state) noexcept
{
    switch (state) {
    case StageState::on:          return "on";
    case StageState::off:         return "off";
    case StageState::turning_on:  return "turning_on";
    case StageState::turning_off: return "turning_off";
    }
    return "unknown";
}

bool AudioProcessorChain::append(const Stage& stage) noexcept
{
    if (is_prepared() || count_ == max_stages || stage.processor == nullptr)
        return false;

    for (std::size_t i = 0; i < count_; ++i)
        if (stages_[i].processor == stage.processor)
            return false;

    stages_[count_] = stage;
    hold_gain(stages_[count_], 1.0);
    published_[count_].store(static_cast<std::uint8_t>(StageState::on), std::memory_order_relaxed);
    ++count_;
    return true;
}

bool AudioProcessorChain::set_bypassed(std::size_t index, bool bypassed) noexcept
{
    if (index >= count_)
        return false;
    stages_[index].bypassed = bypassed;
    return true;
}

bool AudioProcessorChain::is_bypassed(std::size_t index) const noexcept
{
    return index < count_ && stages_[index].bypassed;
}

bool AudioProcessorChain::configure_enabled(std::size_t index, bool enabled) noexcept
{
    if (index >= count_)
        return false;
    stages_[index].configured = enabled;
    return true;
}

bool AudioProcessorChain::set_enabled(std::size_t index, bool enabled) noexcept
{
    if (index >= count_)
        return false;
    Stage& s = stages_[index];
    s.configured = enabled;
    // Coming back from off while stopped: start from fresh state, never
    // from state frozen while the stage was skipped.
    if (enabled && s.state != StageState::on && is_prepared())
        s.reset(*s.processor);
    s.enabled = enabled;
    s.state = enabled ? StageState::on : StageState::off;
    hold_gain(s, enabled ? 1.0 : 0.0);
    s.warm_remaining = 0;
    s.off_deferred = false;
    publish(index);
    return true;
}

bool AudioProcessorChain::set_protection_stage(std::size_t index) noexcept
{
    if (index != no_stage && index >= count_)
        return false;
    protection_stage_ = index;
    for (std::size_t i = 0; i < count_; ++i)
        stages_[i].off_deferred = false;
    return true;
}

bool AudioProcessorChain::protection_off_deferred() const noexcept
{
    return protection_stage_ < count_ && stages_[protection_stage_].off_deferred;
}

bool AudioProcessorChain::set_enabled_live(std::size_t index, bool enabled) noexcept
{
    if (index >= count_)
        return false;
    Stage& s = stages_[index];
    if (!is_prepared()) {
        s.enabled = enabled;
        s.state = enabled ? StageState::on : StageState::off;
        hold_gain(s, enabled ? 1.0 : 0.0);
        s.warm_remaining = 0;
        s.off_deferred = false;
        publish(index);
        return true;
    }
    if (s.enabled == enabled)
        return true;
    s.enabled = enabled;
    if (enabled) {
        if (s.off_deferred) {
            // A deferred switch-off that never started: still fully on.
            s.off_deferred = false;
            publish(index);
            return true;
        }
        if (s.state == StageState::off) {
            // Fresh start: settle pending ramps, re-arm, warm up, then
            // crossfade in.
            s.settle(*s.processor);
            s.rearm(*s.processor);
            s.warm_remaining = s.warmup(*s.processor);
            hold_gain(s, 0.0);
        }
        // From turning_off: reverse from the current gain (no re-arm; the
        // stage has been processing all along).
        s.state = StageState::turning_on;
        move_gain(s, 1.0);
    } else {
        if (s.state == StageState::turning_on && s.warm_remaining != 0) {
            // Still warming up: the output is the compensated dry signal.
            s.warm_remaining = 0;
            hold_gain(s, 0.0);
            s.state = StageState::off;
        } else if (index == protection_stage_ && s.state == StageState::on) {
            // Protection stage: decided at the next block start, once no
            // other stage is fading out (start_deferred_protection()).
            s.off_deferred = true;
        } else if (s.state != StageState::off) {
            s.state = StageState::turning_off;
            move_gain(s, 0.0);
        }
    }
    publish(index);
    return true;
}

void AudioProcessorChain::start_deferred_protection() noexcept
{
    if (protection_stage_ >= count_ || !stages_[protection_stage_].off_deferred)
        return;
    for (std::size_t i = 0; i < count_; ++i)
        if (i != protection_stage_ && !stages_[i].bypassed && stages_[i].state == StageState::turning_off)
            return;   // keep protecting until every other fade-out has completed
    Stage& p = stages_[protection_stage_];
    p.off_deferred = false;
    p.state = StageState::turning_off;
    move_gain(p, 0.0);
}

StageState AudioProcessorChain::visible(const Stage& s) noexcept
{
    return s.off_deferred ? StageState::turning_off : s.state;
}

bool AudioProcessorChain::is_enabled(std::size_t index) const noexcept
{
    return index < count_ && stages_[index].configured;
}

bool AudioProcessorChain::live_enabled(std::size_t index) const noexcept
{
    return index < count_ && stages_[index].enabled;
}

StageState AudioProcessorChain::stage_state(std::size_t index) const noexcept
{
    return index < count_ ? visible(stages_[index]) : StageState::off;
}

StageState AudioProcessorChain::published_state(std::size_t index) const noexcept
{
    return index < count_ ? static_cast<StageState>(published_[index].load(std::memory_order_relaxed))
                          : StageState::off;
}

std::uint32_t AudioProcessorChain::warmup_remaining(std::size_t index) const noexcept
{
    return index < count_ ? stages_[index].warm_remaining : 0U;
}

double AudioProcessorChain::switch_gain(std::size_t index) const noexcept
{
    return index < count_ ? stages_[index].smoothed : 0.0;
}

void AudioProcessorChain::hold_gain(Stage& s, double g) noexcept
{
    s.gain.set(g);
    s.smoothed = g;
    std::fill(s.smooth_ring.begin(), s.smooth_ring.end(), g);
    s.smooth_sum = g * static_cast<double>(s.smooth_ring.size());
    s.smooth_pos = 0;
    s.smooth_settled = static_cast<std::uint32_t>(s.smooth_ring.size());
}

void AudioProcessorChain::move_gain(Stage& s, double target) noexcept
{
    if (s.smooth_settled >= s.smooth_ring.size())
        hold_gain(s, s.gain.value());   // from rest: an exact, drift-free window
    s.gain.start(target, switch_ramp_frames_);
    s.smooth_settled = 0;
}

double AudioProcessorChain::next_gain(Stage& s, bool warming) noexcept
{
    const double linear = warming ? s.gain.value() : s.gain.next();
    const auto length = static_cast<std::uint32_t>(s.smooth_ring.size());
    if (length == 0) {
        s.smoothed = linear;
        return linear;
    }
    s.smooth_sum += linear - s.smooth_ring[s.smooth_pos];
    s.smooth_ring[s.smooth_pos] = linear;
    s.smooth_pos = s.smooth_pos + 1U == length ? 0U : s.smooth_pos + 1U;
    if (!warming && !s.gain.active()) {
        if (s.smooth_settled < length)
            ++s.smooth_settled;
    } else {
        s.smooth_settled = 0;
    }
    // Once the window holds only the final value, use it exactly.
    s.smoothed = s.smooth_settled >= length ? linear : s.smooth_sum / static_cast<double>(length);
    return s.smoothed;
}

void AudioProcessorChain::publish(std::size_t index) noexcept
{
    published_[index].store(static_cast<std::uint8_t>(visible(stages_[index])), std::memory_order_relaxed);
}

void AudioProcessorChain::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    for (std::size_t i = 0; i < count_; ++i) {
        Stage& s = stages_[i];
        s.reset(*s.processor);
        std::fill(s.comp_left.begin(), s.comp_left.end(), 0.0F);
        std::fill(s.comp_right.begin(), s.comp_right.end(), 0.0F);
        s.comp_pos = 0;
        s.enabled = s.configured;
        s.state = s.enabled ? StageState::on : StageState::off;
        hold_gain(s, s.enabled ? 1.0 : 0.0);
        s.warm_remaining = 0;
        s.off_deferred = false;
        publish(i);
    }
}

bool AudioProcessorChain::reset_stage(std::size_t index) noexcept
{
    if (index >= count_)
        return false;
    stages_[index].reset(*stages_[index].processor);
    return true;
}

std::uint32_t AudioProcessorChain::latency_samples() const noexcept
{
    if (global_bypass_)
        return 0;

    std::uint32_t total = 0;
    for (std::size_t i = 0; i < count_; ++i)
        if (!stages_[i].bypassed)
            total += stages_[i].latency(*stages_[i].processor);
    return total;
}

std::uint32_t AudioProcessorChain::stage_latency(std::size_t index) const noexcept
{
    return index < count_ ? stages_[index].latency(*stages_[index].processor) : 0U;
}

StageStatus AudioProcessorChain::status(std::size_t index) const noexcept
{
    if (index >= count_)
        return {};

    const Stage& s = stages_[index];
    return {s.name, s.processor->is_prepared(), s.bypassed,
            s.latency(*s.processor), s.error_text(*s.processor), s.configured, published_state(index)};
}

bool AudioProcessorChain::on_prepare(std::uint32_t sample_rate,
                                     std::uint32_t max_frames)
{
    last_error_ = ChainError::none;
    failed_stage_ = no_stage;

    for (std::size_t i = 0; i < count_; ++i) {
        if (!stages_[i].processor->prepare(sample_rate, max_frames)) {
            last_error_ = ChainError::stage_failed;
            failed_stage_ = i;
            return false;
        }
    }

    // Switch buffers: build everything first, commit only on success.
    std::array<std::vector<float>, max_stages> comp_left;
    std::array<std::vector<float>, max_stages> comp_right;
    for (std::size_t i = 0; i < count_; ++i) {
        const std::uint32_t latency = stages_[i].latency(*stages_[i].processor);
        comp_left[i].assign(latency, 0.0F);
        comp_right[i].assign(latency, 0.0F);
    }
    const std::uint32_t smooth_frames = ramp_frames(stage_switch_smooth_ms, sample_rate);
    std::array<std::vector<double>, max_stages> smooth;
    for (std::size_t i = 0; i < count_; ++i)
        smooth[i].assign(smooth_frames, 0.0);
    std::vector<float> dry_left(max_frames, 0.0F);
    std::vector<float> dry_right(max_frames, 0.0F);

    dry_left_ = std::move(dry_left);
    dry_right_ = std::move(dry_right);
    switch_ramp_frames_ = ramp_frames(stage_switch_linear_ms, sample_rate);
    switch_smooth_frames_ = smooth_frames;
    for (std::size_t i = 0; i < count_; ++i) {
        Stage& s = stages_[i];
        s.comp_left = std::move(comp_left[i]);
        s.comp_right = std::move(comp_right[i]);
        s.comp_pos = 0;
        s.smooth_ring = std::move(smooth[i]);
        s.enabled = s.configured;
        s.state = s.enabled ? StageState::on : StageState::off;
        hold_gain(s, s.enabled ? 1.0 : 0.0);
        s.warm_remaining = 0;
        s.off_deferred = false;
        publish(i);
    }
    return true;
}

void AudioProcessorChain::compensate(Stage& s, const AudioBlock& block, float* out_left,
                                     float* out_right) noexcept
{
    const auto length = static_cast<std::uint32_t>(s.comp_left.size());
    if (length == 0) {
        if (out_left != nullptr) {
            std::copy_n(block.left_channel, block.frame_count, out_left);
            std::copy_n(block.right_channel, block.frame_count, out_right);
        }
        return;
    }
    float* const ring_left = s.comp_left.data();
    float* const ring_right = s.comp_right.data();
    std::uint32_t pos = s.comp_pos;
    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        const float in_left = block.left_channel[i];
        const float in_right = block.right_channel[i];
        const float delayed_left = ring_left[pos];
        const float delayed_right = ring_right[pos];
        ring_left[pos] = in_left;
        ring_right[pos] = in_right;
        pos = pos + 1U == length ? 0U : pos + 1U;
        if (out_left != nullptr) {
            out_left[i] = delayed_left;
            out_right[i] = delayed_right;
        }
    }
    s.comp_pos = pos;
}

void AudioProcessorChain::process_transition(Stage& s, const AudioBlock& block) noexcept
{
    // dry = the input delayed by the stage latency; wet = the stage output.
    float* const dry_left = dry_left_.data();
    float* const dry_right = dry_right_.data();
    compensate(s, block, dry_left, dry_right);
    s.processor->process(block);

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        const bool warming = s.warm_remaining != 0;
        if (warming)
            --s.warm_remaining;
        const double g = next_gain(s, warming);
        const double wet_left = block.left_channel[i];
        const double wet_right = block.right_channel[i];
        block.left_channel[i] = static_cast<float>(g * wet_left + (1.0 - g) * dry_left[i]);
        block.right_channel[i] = static_cast<float>(g * wet_right + (1.0 - g) * dry_right[i]);
    }
    if (s.warm_remaining == 0 && !s.gain.active() && s.smooth_settled >= s.smooth_ring.size())
        s.state = s.smoothed >= 1.0 ? StageState::on : StageState::off;
}

void AudioProcessorChain::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor); every
    // stage was prepared with this chain's sample rate and max frames.
    if (global_bypass_)
        return;

    start_deferred_protection();

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        if (!std::isfinite(block.left_channel[i]))
            block.left_channel[i] = 0.0F;
        if (!std::isfinite(block.right_channel[i]))
            block.right_channel[i] = 0.0F;
    }

    for (std::size_t i = 0; i < count_; ++i) {
        Stage& s = stages_[i];
        if (s.bypassed)
            continue;
        switch (s.state) {
        case StageState::on:
            if (!s.comp_left.empty())
                compensate(s, block, nullptr, nullptr);   // keep the ring current
            s.processor->process(block);                   // the v1 path
            break;
        case StageState::off:
            compensate(s, block, block.left_channel, block.right_channel);
            s.settle(*s.processor);
            break;
        case StageState::turning_on:
        case StageState::turning_off:
            process_transition(s, block);
            break;
        }
        publish(i);
    }
}

} // namespace ciayn::dsp
