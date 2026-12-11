// SPDX-License-Identifier: GPL-3.0-or-later
// v1.1 combination matrix: the 32 on/off combinations of the five effect
// switches x {neutral, demo, maximal, maximal 1.2 (width 5, dry 2)}:
//   * static: finite output; |out| <= ceiling whenever the limiter is on
//     (the maximal configuration drives it with +12 dB output gain);
//     chain latency identical for every combination;
//   * live: from all-on, switch to the combination and back while
//     processing: finite, latency constant, every transition click-free
//     (max per-sample step <= 1.5 x the steady-state maximum around it);
//   * the peak with the limiter off is reported (no protection: by design).

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace ciayn;
using namespace ciayn::dsp;

constexpr std::uint32_t fs = 48000;
constexpr std::uint32_t block = 256;

void check(bool ok, const std::string& name)
{
    ciayn::test::check(ok, name.c_str());
}

struct Stereo {
    std::vector<float> l, r;
};

Stereo hot_noise(std::size_t n)
{
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> d(-1.0F, 1.0F);
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        s.l[i] = d(rng);
        s.r[i] = d(rng);
    }
    return s;
}

Stereo tones(std::size_t n)
{
    Stereo s{std::vector<float>(n), std::vector<float>(n)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / fs;
        s.l[i] = static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 220 * t) + 0.1 * std::sin(2 * std::numbers::pi * 1700 * t));
        s.r[i] = static_cast<float>(0.3 * std::sin(2 * std::numbers::pi * 330 * t + 1) + 0.1 * std::sin(2 * std::numbers::pi * 2600 * t));
    }
    return s;
}

enum class Base { neutral, demo, maximal, maximal_v12 };

const char* name(Base b)
{
    return b == Base::neutral ? "neutral" : b == Base::demo ? "demo" : b == Base::maximal ? "maximal" : "maximal 1.2";
}

control::ChainConfig config_of(Base b)
{
    EffectChain c;
    static_cast<void>(backend::apply_preset(c, b == Base::neutral ? backend::Preset::neutral : backend::Preset::demo));
    control::ChainConfig cfg = control::ChainConfig::from(c);
    if (b == Base::maximal || b == Base::maximal_v12) {
        cfg.equalizer.bands = {{60, 12, 1.0}, {3000, 9, 0.7}, {12000, 12, 1.5}};
        cfg.clarity.intensity = 1.0;
        cfg.clarity.presence_boost_db = 6;
        cfg.clarity.detail_boost_db = 4;
        cfg.surround.width = 2.0;
        cfg.surround.depth = 1.0;
        cfg.surround.delay_ms = 20;
        cfg.surround.reverse = true;
        cfg.surround.mix = 0.8;
        cfg.surround.lp_cutoff_hz = 3000;
        cfg.reverb.wet = 1.0;
        cfg.reverb.decay_time_seconds = 6;
        cfg.limiter.output_gain_db = 12;
        cfg.limiter.output_pan = 0.3;
        cfg.limiter.ceiling_db = -3;
    }
    if (b == Base::maximal_v12) {   // 1.2 maxima: width 5, dry 2.0 (wet 1)
        cfg.surround.width = 5.0;
        cfg.reverb.dry = 2.0;
    }
    return cfg;
}

std::unique_ptr<EffectChain> make(const control::ChainConfig& cfg, unsigned combo)
{
    auto c = std::make_unique<EffectChain>();
    control::ChainConfig k = cfg;
    for (std::size_t s = 0; s < effect_stage_count; ++s)
        k.enabled[s] = (combo >> s) & 1U;
    static_cast<void>(k.store(*c));
    static_cast<void>(c->prepare(fs, block));
    return c;
}

LiveUpdate stage_enable(std::size_t stage, bool on)
{
    LiveUpdate u;
    u.target = LiveTarget::stage_enable;
    u.v[0] = static_cast<double>(stage);
    u.v[1] = on ? 1.0 : 0.0;
    return u;
}

double max_step(const Stereo& s, std::size_t from, std::size_t to)
{
    double d = 0;
    for (std::size_t i = std::max<std::size_t>(from, 1); i < to; ++i)
        d = std::max({d, std::fabs(double(s.l[i]) - s.l[i - 1]), std::fabs(double(s.r[i]) - s.r[i - 1])});
    return d;
}

void matrix(Base base)
{
    const control::ChainConfig cfg = config_of(base);
    const double ceiling = std::pow(10.0, cfg.limiter.ceiling_db / 20.0) * (1 + 1e-6);
    const Stereo hot = hot_noise(fs);
    const Stereo smooth = tones(fs * 2 / block * block);
    std::uint32_t latency = 0;
    bool finite = true, held = true, constant = true, clickfree = true;
    double worst_ratio = 0, peak_off = 0, peak_on = 0;
    std::string worst_case;
    for (unsigned combo = 0; combo < 32; ++combo) {
        const bool limiter_on = (combo >> static_cast<unsigned>(EffectStage::limiter)) & 1U;
        // Static.
        {
            auto c = make(cfg, combo);
            if (combo == 0)
                latency = c->latency_samples();
            constant = constant && c->latency_samples() == latency;
            Stereo out = hot;
            for (std::size_t pos = 0; pos < out.l.size(); pos += block) {
                const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(block, out.l.size() - pos));
                c->process(AudioBlock{out.l.data() + pos, out.r.data() + pos, n, fs});
            }
            for (std::size_t i = 0; i < out.l.size(); ++i) {
                const double p = std::max(std::fabs(double(out.l[i])), std::fabs(double(out.r[i])));
                finite = finite && std::isfinite(out.l[i]) && std::isfinite(out.r[i]);
                if (limiter_on) {
                    held = held && p <= ceiling;
                    peak_on = std::max(peak_on, p);
                } else {
                    peak_off = std::max(peak_off, p);
                }
            }
        }
        // Live: all on -> combination at 0.5 s -> all on at 1.25 s.
        {
            auto c = make(cfg, 31);
            Stereo out = smooth;
            const std::size_t t1 = fs / 2 / block * block, t2 = fs * 5 / 4 / block * block;
            for (std::size_t pos = 0; pos < out.l.size(); pos += block) {
                const RtScope rt;
                if (pos == t1 || pos == t2)
                    for (std::size_t s = 0; s < effect_stage_count; ++s)
                        c->apply_live(stage_enable(s, pos == t2 || ((combo >> s) & 1U)));
                c->process(AudioBlock{out.l.data() + pos, out.r.data() + pos, block, fs});
                constant = constant && c->latency_samples() == latency;
            }
            const std::size_t win = fs / 10;   // transitions end within 0.1 s (EQ warm-up + crossfade)
            for (const std::size_t t : {t1, t2}) {
                const double steady = std::max(max_step(out, t - win, t), max_step(out, t + win, t + 2 * win));
                const double during = max_step(out, t, t + win);
                const double ratio = steady > 0 ? during / steady : (during > 0 ? 1e9 : 0);
                if (ratio > worst_ratio) {
                    worst_ratio = ratio;
                    worst_case = "combo " + std::to_string(combo) + (t == t1 ? " (switching)" : " (back on)");
                }
                clickfree = clickfree && during <= 1.5 * steady + 1e-6;
            }
            for (std::size_t i = 0; i < out.l.size(); ++i)
                finite = finite && std::isfinite(out.l[i]) && std::isfinite(out.r[i]);
        }
    }
    const std::string b = name(base);
    std::cout << "    " << b << ": latency " << latency << " samples, peak with limiter on " << peak_on
              << ", with limiter off " << peak_off << " (" << 20 * std::log10(std::max(peak_off, 1e-12))
              << " dBFS), worst transition step ratio " << worst_ratio << " at " << worst_case << "\n";
    check(finite, b + ": 32 combinations, static and live: every sample finite");
    check(held, b + ": |out| <= ceiling on every sample whenever the limiter is on");
    check(constant, b + ": latency " + std::to_string(latency) + " samples for every combination, also during transitions");
    check(clickfree, b + ": every live transition click-free (worst step ratio " + std::to_string(worst_ratio) + ")");
}

} // namespace

int main()
{
    matrix(Base::neutral);
    matrix(Base::demo);
    matrix(Base::maximal);
    matrix(Base::maximal_v12);
    return ciayn::test::finish("combination matrix (v1.1)");
}
