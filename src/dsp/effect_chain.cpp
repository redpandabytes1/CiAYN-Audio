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
    assert(ok && chain_.stage_count() == effect_stage_count);
}

} // namespace ciayn::dsp
