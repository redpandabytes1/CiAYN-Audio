// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_processor_chain.hpp>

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

bool AudioProcessorChain::append(const Stage& stage) noexcept
{
    if (is_prepared() || count_ == max_stages || stage.processor == nullptr)
        return false;

    for (std::size_t i = 0; i < count_; ++i)
        if (stages_[i].processor == stage.processor)
            return false;

    stages_[count_] = stage;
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

void AudioProcessorChain::reset() noexcept
{
    CIAYN_ASSERT_CONTROL_THREAD();
    for (std::size_t i = 0; i < count_; ++i)
        stages_[i].reset(*stages_[i].processor);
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
            s.latency(*s.processor), s.error_text(*s.processor)};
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
    return true;
}

void AudioProcessorChain::do_process(const AudioBlock& block) noexcept
{
    // Preconditions are guaranteed by the caller (see AudioProcessor); every
    // stage was prepared with this chain's sample rate and max frames.
    if (global_bypass_)
        return;

    for (std::uint32_t i = 0; i < block.frame_count; ++i) {
        if (!std::isfinite(block.left_channel[i]))
            block.left_channel[i] = 0.0F;
        if (!std::isfinite(block.right_channel[i]))
            block.right_channel[i] = 0.0F;
    }

    for (std::size_t i = 0; i < count_; ++i)
        if (!stages_[i].bypassed)
            stages_[i].processor->process(block);
}

} // namespace ciayn::dsp
