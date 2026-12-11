// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/effect_chain.hpp>

#include <cassert>

namespace ciayn::dsp {

namespace {

ReverbConfig default_chain_reverb() noexcept
{
    ReverbConfig config;
    config.wet = 0.0;   // no ambience in the default chain (exact reverb bypass)
    return config;
}

} // namespace

const char* to_string(EffectStage stage) noexcept
{
    switch (stage) {
    case EffectStage::equalizer: return "FIR Equalizer";
    case EffectStage::clarity:   return "Clarity Enhancer";
    case EffectStage::surround:  return "Differential Surround";
    case EffectStage::reverb:    return "Stereo Reverb";
    case EffectStage::limiter:   return "Master Limiter";
    }
    return "unknown";
}

void EffectChain::apply_live(const LiveUpdate& update) noexcept
{
    switch (update.target) {
    case LiveTarget::limiter_ceiling:
    case LiveTarget::limiter_release:
    case LiveTarget::limiter_output:
        limiter_.apply_live(update);
        break;
    case LiveTarget::surround_width:
    case LiveTarget::surround_depth:
    case LiveTarget::surround_extra:
        surround_.apply_live(update);
        break;
    case LiveTarget::clarity_boosts:
    case LiveTarget::clarity_detector:
        clarity_.apply_live(update);
        break;
    case LiveTarget::reverb_mix:
    case LiveTarget::reverb_decay:
        reverb_.apply_live(update);
        break;
    case LiveTarget::eq_switch:
        equalizer_.apply_live(update);
        break;
    case LiveTarget::stage_enable: {
        const double stage = update.v[0];
        if (stage >= 0.0 && stage < static_cast<double>(effect_stage_count))
            chain_.set_enabled_live(static_cast<std::size_t>(stage), update.v[1] != 0.0);
        break;
    }
    case LiveTarget::none:
        break;
    }
}

EffectChain::EffectChain()
    : reverb_(default_chain_reverb())
{
    // Fixed default order; the limiter is last. Cannot fail: the chain is
    // empty, unprepared and has room for five distinct stages.
    [[maybe_unused]] bool ok = true;
    ok = chain_.add_stage(equalizer_, to_string(EffectStage::equalizer)) && ok;
    ok = chain_.add_stage(clarity_, to_string(EffectStage::clarity)) && ok;
    ok = chain_.add_stage(surround_, to_string(EffectStage::surround)) && ok;
    ok = chain_.add_stage(reverb_, to_string(EffectStage::reverb)) && ok;
    ok = chain_.add_stage(limiter_, to_string(EffectStage::limiter)) && ok;
    // 1.2: the limiter never fades out while another effect is fading out.
    ok = chain_.set_protection_stage(index(EffectStage::limiter)) && ok;
    assert(ok && chain_.stage_count() == effect_stage_count);
}

} // namespace ciayn::dsp
