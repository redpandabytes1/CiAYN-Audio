// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor_chain.hpp>
#include <ciayn/dsp/clarity_enhancer.hpp>
#include <ciayn/dsp/differential_surround.hpp>
#include <ciayn/dsp/fir_equalizer.hpp>
#include <ciayn/dsp/master_limiter.hpp>
#include <ciayn/dsp/stereo_reverb.hpp>

#include <cstddef>
#include <cstdint>

namespace ciayn::dsp {

// Stages of the default chain, in processing order.
enum class EffectStage : std::size_t {
    equalizer = 0,
    clarity = 1,
    surround = 2,
    reverb = 3,
    limiter = 4,
};

inline constexpr std::size_t effect_stage_count = 5;

[[nodiscard]]
const char* to_string(EffectStage stage) noexcept;

// The CiAYN five-effect chain (v1). Owns one instance of each effect and
// processes them in the fixed default order:
//
//   FIR Equalizer -> Clarity -> Differential Surround -> Stereo Reverb
//   -> Master Limiter
//
// The Master Limiter is always the last stage. The order is not
// configurable in v1.
//
// Defaults: every effect uses its own default configuration, except the
// reverb, whose wet level is 0 (exact reverb bypass) so that the default
// chain adds no ambience. The default chain is therefore: flat 1023-tap FIR
// (511 samples delay), clarity off, surround neutral, reverb off, limiter at
// -1 dBFS with 5 ms lookahead.
//
// Lifecycle (control thread, processing stopped):
//   1. configure effects through the typed accessors (set_config()),
//   2. set stage / global bypass,
//   3. prepare(sample_rate, max_frames),
//   4. audio thread: accepts(block) then process(block),
//   5. stop processing before any reconfiguration, then prepare() again.
//
// Do not call prepare() on an individual effect: always prepare the chain.
// Bypass changes are not supported while the audio callback runs (v1).
class EffectChain {
public:
    EffectChain();

    EffectChain(const EffectChain&) = delete;
    EffectChain& operator=(const EffectChain&) = delete;
    EffectChain(EffectChain&&) = delete;
    EffectChain& operator=(EffectChain&&) = delete;

    // Typed access for configuration (set_config()) while stopped.
    [[nodiscard]] FirEqualizer& equalizer() noexcept { return equalizer_; }
    [[nodiscard]] ClarityEnhancer& clarity() noexcept { return clarity_; }
    [[nodiscard]] DifferentialSurround& surround() noexcept { return surround_; }
    [[nodiscard]] StereoReverb& reverb() noexcept { return reverb_; }
    [[nodiscard]] MasterLimiter& limiter() noexcept { return limiter_; }

    [[nodiscard]] const FirEqualizer& equalizer() const noexcept { return equalizer_; }
    [[nodiscard]] const ClarityEnhancer& clarity() const noexcept { return clarity_; }
    [[nodiscard]] const DifferentialSurround& surround() const noexcept { return surround_; }
    [[nodiscard]] const StereoReverb& reverb() const noexcept { return reverb_; }
    [[nodiscard]] const MasterLimiter& limiter() const noexcept { return limiter_; }

    // Prepares all five effects in order. On failure the chain is
    // unprepared and failed_stage() names the effect.
    [[nodiscard]]
    bool prepare(std::uint32_t sample_rate, std::uint32_t max_frames)
    {
        return chain_.prepare(sample_rate, max_frames);
    }

    [[nodiscard]]
    bool is_prepared() const noexcept { return chain_.is_prepared(); }

    [[nodiscard]]
    bool accepts(const AudioBlock& block) const noexcept { return chain_.accepts(block); }

    // Real-time processing (see AudioProcessorChain::process()).
    void process(const AudioBlock& block) noexcept { chain_.process(block); }

    // Real-time (M15): routes a live update to its effect. Call from the
    // audio thread between blocks, only while the chain is prepared (or
    // from the control thread while the audio side is quiescent).
    void apply_live(const LiveUpdate& update) noexcept;

    void reset() noexcept { chain_.reset(); }
    bool reset_stage(EffectStage stage) noexcept { return chain_.reset_stage(index(stage)); }

    bool set_bypassed(EffectStage stage, bool bypassed) noexcept
    {
        return chain_.set_bypassed(index(stage), bypassed);
    }

    [[nodiscard]]
    bool is_bypassed(EffectStage stage) const noexcept { return chain_.is_bypassed(index(stage)); }

    // v1.1 effect switches (see AudioProcessorChain): set_enabled() is
    // immediate, while stopped; configure_enabled() only records the state
    // the next prepare() starts from (safe while running). Live changes use
    // LiveTarget::stage_enable.
    bool set_enabled(EffectStage stage, bool enabled) noexcept
    {
        return chain_.set_enabled(index(stage), enabled);
    }

    bool configure_enabled(EffectStage stage, bool enabled) noexcept
    {
        return chain_.configure_enabled(index(stage), enabled);
    }

    [[nodiscard]]
    bool is_enabled(EffectStage stage) const noexcept { return chain_.is_enabled(index(stage)); }

    // Any thread: the state published by the audio thread.
    [[nodiscard]]
    StageState stage_state(EffectStage stage) const noexcept
    {
        return chain_.published_state(index(stage));
    }

    void set_global_bypass(bool bypassed) noexcept { chain_.set_global_bypass(bypassed); }

    [[nodiscard]]
    bool global_bypass() const noexcept { return chain_.global_bypass(); }

    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept { return chain_.latency_samples(); }

    [[nodiscard]]
    std::uint32_t stage_latency(EffectStage stage) const noexcept
    {
        return chain_.stage_latency(index(stage));
    }

    [[nodiscard]]
    StageStatus status(EffectStage stage) const noexcept { return chain_.status(index(stage)); }

    [[nodiscard]]
    ChainError last_error() const noexcept { return chain_.last_error(); }

    // The failed effect after an unsuccessful prepare(); only meaningful
    // when last_error() == ChainError::stage_failed.
    [[nodiscard]]
    EffectStage failed_stage() const noexcept
    {
        return static_cast<EffectStage>(chain_.failed_stage());
    }

    [[nodiscard]]
    const AudioProcessorChain& chain() const noexcept { return chain_; }

private:
    static constexpr std::size_t index(EffectStage stage) noexcept
    {
        return static_cast<std::size_t>(stage);
    }

    // Declared before chain_: the chain holds pointers to these members.
    FirEqualizer equalizer_;
    ClarityEnhancer clarity_;
    DifferentialSurround surround_;
    StereoReverb reverb_;
    MasterLimiter limiter_;
    AudioProcessorChain chain_;
};

} // namespace ciayn::dsp
