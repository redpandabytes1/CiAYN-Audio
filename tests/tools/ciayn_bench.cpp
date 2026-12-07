// SPDX-License-Identifier: GPL-3.0-or-later
// ciayn_bench (test only, never installed): CPU cost of the effect chain,
// offline, single thread, 48 kHz, 256-frame blocks, 20 s of stereo noise
// per measurement. Reports % of one core (processing time / audio time)
// and the worst block time against the 5.33 ms block period:
//   * all effects on / all off, and each effect alone (cost = alone - all off);
//   * continuous switching (every effect toggled every 50 ms);
// for the neutral, demo and maximal configurations.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/live_update.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

namespace {

using namespace ciayn;
using namespace ciayn::dsp;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t fs = 48000;
constexpr std::uint32_t block = 256;
constexpr std::size_t seconds = 20;

control::ChainConfig config_of(int which)
{
    EffectChain c;
    static_cast<void>(backend::apply_preset(c, which == 0 ? backend::Preset::neutral : backend::Preset::demo));
    control::ChainConfig cfg = control::ChainConfig::from(c);
    if (which == 2) {
        cfg.equalizer.bands = {{60, 6, 1.0}, {3000, 4, 0.7}, {12000, 6, 1.5}};
        cfg.clarity.intensity = 1.0;
        cfg.surround.width = 1.5;
        cfg.surround.depth = 1.0;
        cfg.surround.delay_ms = 10;
        cfg.surround.reverse = true;
        cfg.surround.mix = 0.8;
        cfg.surround.lp_cutoff_hz = 6000;
        cfg.reverb.wet = 0.5;
        cfg.limiter.output_gain_db = 6;
        cfg.limiter.output_pan = 0.2;
    }
    return cfg;
}

struct Result {
    double core_percent;
    double worst_block_ms;
};

Result run(const control::ChainConfig& base, unsigned combo, bool toggling)
{
    auto c = std::make_unique<EffectChain>();
    control::ChainConfig k = base;
    for (std::size_t s = 0; s < effect_stage_count; ++s)
        k.enabled[s] = (combo >> s) & 1U;
    static_cast<void>(k.store(*c));
    static_cast<void>(c->prepare(fs, block));
    std::mt19937 rng(1);
    std::uniform_real_distribution<float> d(-0.5F, 0.5F);
    std::vector<float> src(fs * 2);
    for (float& x : src)
        x = d(rng);
    std::vector<float> l(block), r(block);
    const std::size_t blocks = seconds * fs / block;
    const std::size_t toggle_every = fs / 20 / block;   // ~50 ms
    double total = 0, worst = 0;
    bool state = true;
    for (std::size_t b = 0; b < blocks; ++b) {
        const std::size_t off = (b * block) % (fs - block);
        std::copy_n(src.begin() + static_cast<long>(off), block, l.begin());
        std::copy_n(src.begin() + static_cast<long>(fs + off), block, r.begin());
        const auto t0 = Clock::now();
        if (toggling && b % toggle_every == 0) {
            state = !state;
            for (std::size_t s = 0; s < effect_stage_count; ++s) {
                LiveUpdate u;
                u.target = LiveTarget::stage_enable;
                u.v[0] = static_cast<double>(s);
                u.v[1] = state ? 1.0 : 0.0;
                c->apply_live(u);
            }
        }
        c->process(AudioBlock{l.data(), r.data(), block, fs});
        const double dt = std::chrono::duration<double>(Clock::now() - t0).count();
        total += dt;
        worst = std::max(worst, dt);
    }
    return {100.0 * total / static_cast<double>(seconds), worst * 1000.0};
}

} // namespace

int main()
{
    const char* names[] = {"neutral", "demo", "maximal"};
    const char* stages[] = {"equalizer", "clarity", "surround", "reverb", "limiter"};
    std::printf("CPU, %% of one core (48 kHz, %u-frame blocks = %.2f ms; %zu s per run); worst block in ms\n", block,
                1000.0 * block / fs, seconds);
    for (int w = 0; w < 3; ++w) {
        const control::ChainConfig cfg = config_of(w);
        const Result on = run(cfg, 31, false);
        const Result off = run(cfg, 0, false);
        const Result tog = run(cfg, 31, true);
        std::printf("\n[%s]\n  all on            %6.3f %%   worst %.3f ms\n  all off           %6.3f %%   worst %.3f ms\n"
                    "  toggling (50 ms)  %6.3f %%   worst %.3f ms\n",
                    names[w], on.core_percent, on.worst_block_ms, off.core_percent, off.worst_block_ms,
                    tog.core_percent, tog.worst_block_ms);
        for (unsigned s = 0; s < 5; ++s) {
            const Result alone = run(cfg, 1U << s, false);
            std::printf("  %-10s alone   %6.3f %%   (stage cost %+.3f %%)   worst %.3f ms\n", stages[s],
                        alone.core_percent, alone.core_percent - off.core_percent, alone.worst_block_ms);
        }
    }
    return 0;
}
