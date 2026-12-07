// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include <cassert>
#include <cstdint>

namespace ciayn::dsp {

// Common interface for every CiAYN DSP processor.
//
// Lifecycle
// ---------
// 1. prepare(sample_rate, max_frames)
//    Non-real-time setup. Called from a control thread before audio
//    starts, and again whenever the sample rate or maximum block size
//    changes. Implementations may allocate memory and compute
//    coefficients here. prepare() must never run concurrently with
//    process().
//
// 2. process(block)
//    Real-time processing, in place, on the block's sample arrays.
//    Implementations must not allocate memory, acquire blocking locks,
//    perform file/network I/O, throw, or execute any other blocking
//    operation.
//
// 3. apply_live(update)  (processors with live parameters, M15)
//    Real-time: called by the audio thread between blocks with an update
//    derived on the control thread. Same rules as process().
//
// Configuration ownership (M15)
// -----------------------------
// set_config(), config(), prepare() and reset() belong to the single
// control thread. set_config() may run while audio is processing because
// do_process()/apply_live() never read the stored configuration; it takes
// effect at the next prepare(), which runs only while the audio side is
// quiescent. See thread_role.hpp; debug builds assert the contract.
//
// Validation contract
// -------------------
// The caller (normally the backend adapter) validates each block once,
// before calling process(), using accepts(block). process() has these
// preconditions:
//
// - the processor has been successfully prepared;
// - block.is_valid() is true;
// - block.sample_rate equals the prepared sample rate;
// - block.frame_count does not exceed the prepared max_frames.
//
// DSP implementations rely on these preconditions and must not
// re-validate the block inside the real-time path. Debug builds check
// them with an assertion; release builds do not check them at all.
//
// Implementations override on_prepare() (optional) and do_process().
class AudioProcessor {
public:
    virtual ~AudioProcessor() = default;

    // Polymorphic base: copying or moving through the base type would
    // slice the derived processor's state.
    AudioProcessor(const AudioProcessor&) = delete;
    AudioProcessor& operator=(const AudioProcessor&) = delete;
    AudioProcessor(AudioProcessor&&) = delete;
    AudioProcessor& operator=(AudioProcessor&&) = delete;

    // Non-real-time setup. Returns false, and leaves the processor
    // unprepared, if sample_rate or max_frames is zero or if the
    // implementation's on_prepare() rejects the configuration.
    // May propagate exceptions from on_prepare() (e.g. std::bad_alloc);
    // the processor is then also left unprepared.
    [[nodiscard]]
    bool prepare(std::uint32_t sample_rate, std::uint32_t max_frames)
    {
        CIAYN_ASSERT_CONTROL_THREAD();   // never from the audio thread (M15 contract)
        sample_rate_ = 0;
        max_frames_ = 0;

        if (sample_rate == 0 || max_frames == 0)
            return false;

        if (!on_prepare(sample_rate, max_frames))
            return false;

        sample_rate_ = sample_rate;
        max_frames_ = max_frames;
        return true;
    }

    [[nodiscard]]
    bool is_prepared() const noexcept
    {
        return sample_rate_ != 0;
    }

    [[nodiscard]]
    std::uint32_t prepared_sample_rate() const noexcept
    {
        return sample_rate_;
    }

    [[nodiscard]]
    std::uint32_t prepared_max_frames() const noexcept
    {
        return max_frames_;
    }

    // True if block satisfies every precondition of process().
    // Intended for the caller/backend, once per block, before process().
    [[nodiscard]]
    bool accepts(const AudioBlock& block) const noexcept
    {
        return is_prepared()
            && block.is_valid()
            && block.sample_rate == sample_rate_
            && block.frame_count <= max_frames_;
    }

    // Real-time processing. See the validation contract above.
    // The block's pointers and metadata are read-only; the samples they
    // point to are modified in place.
    void process(const AudioBlock& block) noexcept
    {
        assert(accepts(block) && "AudioProcessor::process precondition violated");
        do_process(block);
    }

protected:
    AudioProcessor() = default;

    // Implementation-specific setup. Arguments are already known to be
    // nonzero. Return false to reject the configuration.
    virtual bool on_prepare(std::uint32_t /*sample_rate*/,
                            std::uint32_t /*max_frames*/)
    {
        return true;
    }

private:
    // Implementation-specific real-time processing. Preconditions hold.
    virtual void do_process(const AudioBlock& block) noexcept = 0;

    std::uint32_t sample_rate_{0};
    std::uint32_t max_frames_{0};
};

} // namespace ciayn::dsp
