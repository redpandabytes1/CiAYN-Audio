// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/effect_chain.hpp>

#include "test_check.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <vector>

namespace {

using namespace ciayn::dsp;
using ciayn::test::check;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 512;
constexpr double kPi = std::numbers::pi;
constexpr std::size_t kStages = effect_stage_count;

using Signal = std::vector<float>;
using Active = std::array<bool, kStages>;
constexpr Active all_active{true, true, true, true, true};

struct Stereo {
    Signal left;
    Signal right;
};

Signal noise(std::size_t n, std::uint32_t seed, float amplitude)
{
    Signal s(n);
    std::uint32_t state = seed;
    for (float& v : s) {
        state = state * 1664525U + 1013904223U;
        v = amplitude * (static_cast<float>(state >> 8) / 8388608.0F - 1.0F);
    }
    return s;
}

Stereo program(std::size_t n, float amplitude = 0.3F)
{
    Stereo s{noise(n, 1, amplitude), noise(n, 2, amplitude)};
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / kRate;
        s.left[i] += static_cast<float>(0.2 * std::sin(2.0 * kPi * 220.0 * t));
        s.right[i] += static_cast<float>(0.15 * std::sin(2.0 * kPi * 330.0 * t));
    }
    return s;
}

// ------------------------------------------------------------------
// Configurations shared by the chain and the standalone reference
// ------------------------------------------------------------------

FirEqualizerConfig eq_config()
{
    FirEqualizerConfig c;
    c.bands = {{100.0, 4.0, 1.5}, {3000.0, -3.0, 1.0}};
    return c;
}

ClarityConfig clarity_config()
{
    ClarityConfig c;
    c.intensity = 0.8;
    return c;
}

DifferentialSurroundConfig surround_config()
{
    DifferentialSurroundConfig c;
    c.width = 1.4;
    c.depth = 0.5;
    return c;
}

ReverbConfig reverb_config()
{
    ReverbConfig c;
    c.wet = 0.3;
    c.decay_time_seconds = 1.5;
    return c;
}

MasterLimiterConfig limiter_config()
{
    MasterLimiterConfig c;
    c.ceiling_db = -1.0;
    c.lookahead_ms = 5.0;
    c.release_ms = 100.0;
    return c;
}

bool configure(EffectChain& chain)
{
    return chain.equalizer().set_config(eq_config()) == FirEqError::none
        && chain.clarity().set_config(clarity_config()) == ClarityError::none
        && chain.surround().set_config(surround_config()) == SurroundError::none
        && chain.reverb().set_config(reverb_config()) == ReverbError::none
        && chain.limiter().set_config(limiter_config()) == LimiterError::none;
}

// Standalone processors in the default order, driven manually.
struct Reference {
    FirEqualizer eq{eq_config()};
    ClarityEnhancer clarity{clarity_config()};
    DifferentialSurround surround{surround_config()};
    StereoReverb reverb{reverb_config()};
    MasterLimiter limiter{limiter_config()};

    bool prepare(std::uint32_t rate = kRate, std::uint32_t frames = kMaxFrames)
    {
        return eq.prepare(rate, frames) && clarity.prepare(rate, frames)
            && surround.prepare(rate, frames) && reverb.prepare(rate, frames)
            && limiter.prepare(rate, frames);
    }

    // order: indices into the stage list, processed in that sequence.
    void process(const AudioBlock& block, const Active& active = all_active,
                 std::array<std::size_t, kStages> order = {0, 1, 2, 3, 4})
    {
        for (const std::size_t s : order) {
            if (!active[s])
                continue;
            switch (s) {
            case 0: eq.process(block); break;
            case 1: clarity.process(block); break;
            case 2: surround.process(block); break;
            case 3: reverb.process(block); break;
            default: limiter.process(block); break;
            }
        }
    }
};

template <typename Processor>
void run(Processor& p, Stereo& io, std::initializer_list<std::uint32_t> sizes_list = {kMaxFrames})
{
    const std::vector<std::uint32_t> sizes(sizes_list);
    std::size_t offset = 0;
    std::size_t next = 0;
    while (offset < io.left.size()) {
        const auto remaining = static_cast<std::uint32_t>(io.left.size() - offset);
        const std::uint32_t frames = std::min(sizes[next % sizes.size()], remaining);
        ++next;
        p.process(AudioBlock{io.left.data() + offset, io.right.data() + offset, frames, kRate});
        offset += frames;
    }
}

bool same(const Stereo& a, const Stereo& b) { return a.left == b.left && a.right == b.right; }

double peak(const Stereo& s)
{
    double p = 0.0;
    for (std::size_t i = 0; i < s.left.size(); ++i)
        p = std::max({p, std::fabs(static_cast<double>(s.left[i])),
                      std::fabs(static_cast<double>(s.right[i]))});
    return p;
}

bool finite(const Stereo& s)
{
    const auto f = [](float v) { return std::isfinite(v); };
    return std::all_of(s.left.begin(), s.left.end(), f)
        && std::all_of(s.right.begin(), s.right.end(), f);
}

// ------------------------------------------------------------------
// Tests
// ------------------------------------------------------------------

void test_default_chain()
{
    EffectChain chain;
    check(chain.prepare(kRate, kMaxFrames) && chain.is_prepared(), "Default chain prepares at 48 kHz");

    const char* expected[] = {"FIR Equalizer", "Clarity Enhancer", "Differential Surround",
                              "Stereo Reverb", "Master Limiter"};
    bool names = true;
    for (std::size_t i = 0; i < kStages; ++i) {
        const auto st = chain.status(static_cast<EffectStage>(i));
        names = names && std::strcmp(st.name, expected[i]) == 0 && st.prepared && !st.bypassed;
    }
    check(names && chain.chain().stage_count() == kStages,
          "Stage order: EQ, Clarity, Surround, Reverb, Limiter (limiter last)");

    check(chain.reverb().config().wet == 0.0 && chain.reverb().is_bypassed()
              && chain.clarity().is_bypassed() && chain.surround().is_bypassed(),
          "Default chain: clarity, surround and reverb are transparent (exact bypass)");

    std::printf("[INFO] Default chain latency at 48 kHz: %u samples (EQ %u + limiter %u)\n",
                chain.latency_samples(), chain.stage_latency(EffectStage::equalizer),
                chain.stage_latency(EffectStage::limiter));
    check(chain.latency_samples() == 751 && chain.stage_latency(EffectStage::equalizer) == 511
              && chain.stage_latency(EffectStage::limiter) == 240,
          "Default latency = 511 (1023-tap FIR) + 240 (5 ms lookahead) = 751 samples");

    // Quiet input (below the ceiling): output = input delayed by 751 frames
    // through a flat FIR.
    const Stereo in = program(9600, 0.1F);
    Stereo io = in;
    run(chain, io);
    double err = 0.0;
    for (std::size_t i = 751; i < in.left.size(); ++i)
        err = std::max({err, std::fabs(static_cast<double>(io.left[i]) - static_cast<double>(in.left[i - 751])),
                        std::fabs(static_cast<double>(io.right[i]) - static_cast<double>(in.right[i - 751]))});
    std::printf("[INFO] Default chain vs delayed input: max abs error %.3e\n", err);
    check(err < 1e-5, "Default chain: quiet input is delayed by 751 frames, otherwise unchanged");
}

void test_matches_reference_and_order()
{
    EffectChain chain;
    static_cast<void>(configure(chain));
    check(chain.prepare(kRate, kMaxFrames), "Fully configured chain prepares");

    Reference ref;
    static_cast<void>(ref.prepare());

    const Stereo in = program(24000);
    Stereo a = in;
    Stereo b = in;
    run(chain, a);
    run(ref, b);
    check(same(a, b), "Five-effect chain is bit-identical to the standalone effects in order");

    Reference swapped;
    static_cast<void>(swapped.prepare());
    Stereo c = in;
    std::size_t offset = 0;
    while (offset < c.left.size()) {
        const auto frames = static_cast<std::uint32_t>(std::min<std::size_t>(kMaxFrames, c.left.size() - offset));
        swapped.process({c.left.data() + offset, c.right.data() + offset, frames, kRate},
                        all_active, {0, 1, 3, 2, 4});
        offset += frames;
    }
    check(!same(a, c), "Changing the order (reverb before surround) changes the output");
}

void test_stage_bypass()
{
    const Stereo in = program(12000);
    bool omitted_ok = true;
    bool latency_ok = true;
    for (std::size_t k = 0; k < kStages; ++k) {
        EffectChain chain;
        static_cast<void>(configure(chain));
        static_cast<void>(chain.set_bypassed(static_cast<EffectStage>(k), true));
        static_cast<void>(chain.prepare(kRate, kMaxFrames));

        Reference ref;
        static_cast<void>(ref.prepare());
        Active active = all_active;
        active[k] = false;

        Stereo a = in;
        Stereo b = in;
        run(chain, a);
        std::size_t offset = 0;
        while (offset < b.left.size()) {
            const auto frames = static_cast<std::uint32_t>(std::min<std::size_t>(kMaxFrames, b.left.size() - offset));
            ref.process({b.left.data() + offset, b.right.data() + offset, frames, kRate}, active);
            offset += frames;
        }
        omitted_ok = omitted_ok && same(a, b);

        std::uint32_t expected = 0;
        for (std::size_t j = 0; j < kStages; ++j)
            if (j != k)
                expected += chain.stage_latency(static_cast<EffectStage>(j));
        latency_ok = latency_ok && chain.latency_samples() == expected;
    }
    check(omitted_ok, "Bypassing each stage equals the reference without that stage (bit-exact)");
    check(latency_ok, "Chain latency excludes the bypassed stage");
}

// Sequential, offline test: processing is stopped between blocks, the
// bypass flag is changed, then processing resumes. Not live switching.
void test_bypass_transitions()
{
    const Stereo in = program(3U * 4800U);
    bool ok = true;
    for (std::size_t k = 0; k < kStages; ++k) {
        const auto stage = static_cast<EffectStage>(k);
        EffectChain chain;
        static_cast<void>(configure(chain));
        static_cast<void>(chain.prepare(kRate, kMaxFrames));

        Reference ref;
        static_cast<void>(ref.prepare());

        Stereo a = in;
        Stereo b = in;
        for (std::size_t blk = 0; blk < 3; ++blk) {
            static_cast<void>(chain.set_bypassed(stage, blk == 1));
            Active active = all_active;
            active[k] = blk != 1;
            for (std::size_t off = blk * 4800U; off < (blk + 1U) * 4800U; off += 480U) {
                chain.process({a.left.data() + off, a.right.data() + off, 480, kRate});
                ref.process({b.left.data() + off, b.right.data() + off, 480, kRate}, active);
            }
        }
        ok = ok && same(a, b);
    }
    check(ok, "Stage bypassed for block 2 only: state frozen and resumed (matches reference, all 5 stages)");

    // reset_stage(): restart the reverb with fresh state.
    EffectChain chain;
    static_cast<void>(configure(chain));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));
    Reference ref;
    static_cast<void>(ref.prepare());
    Stereo a = in;
    Stereo b = in;
    run(chain, a);
    run(ref, b);
    static_cast<void>(chain.reset_stage(EffectStage::reverb));
    ref.reverb.reset();
    Stereo a2 = in;
    Stereo b2 = in;
    run(chain, a2);
    run(ref, b2);
    check(same(a2, b2), "reset_stage(reverb) restarts only the reverb with fresh state");
}

void test_global_bypass()
{
    EffectChain chain;
    static_cast<void>(configure(chain));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));
    chain.set_global_bypass(true);

    Stereo in = program(4800);
    in.left[100] = std::numeric_limits<float>::quiet_NaN();
    Stereo io = in;
    run(chain, io);
    check(std::memcmp(io.left.data(), in.left.data(), in.left.size() * sizeof(float)) == 0
              && std::memcmp(io.right.data(), in.right.data(), in.right.size() * sizeof(float)) == 0
              && chain.latency_samples() == 0,
          "Global bypass: bit-identical output (NaN untouched), latency 0");

    // Blocks 1, (bypassed) 2, 3 equal blocks 1, 3 on a second chain.
    EffectChain a;
    EffectChain b;
    static_cast<void>(configure(a));
    static_cast<void>(configure(b));
    static_cast<void>(a.prepare(kRate, kMaxFrames));
    static_cast<void>(b.prepare(kRate, kMaxFrames));
    Stereo b1 = program(4800);
    Stereo b2 = program(4800);
    Stereo b3 = program(4800);
    for (float& v : b3.left)
        v *= 0.5F;
    Stereo a1 = b1, a2 = b2, a3 = b3;
    run(a, a1);
    a.set_global_bypass(true);
    run(a, a2);
    a.set_global_bypass(false);
    run(a, a3);
    run(b, b1);
    run(b, b3);
    check(same(a3, b3), "Global bypass does not advance any stage state");
}

void test_reset()
{
    EffectChain fresh;
    static_cast<void>(configure(fresh));
    static_cast<void>(fresh.prepare(kRate, kMaxFrames));
    const Stereo in = program(9600);
    Stereo ref = in;
    run(fresh, ref);

    EffectChain used;
    static_cast<void>(configure(used));
    static_cast<void>(used.prepare(kRate, kMaxFrames));
    Stereo warm = program(20000, 0.8F);
    run(used, warm);
    Stereo carry = in;
    run(used, carry);
    check(!same(carry, ref), "Without reset, chain state carries over");

    used.reset();
    Stereo after = in;
    run(used, after);
    check(same(after, ref), "After reset(), chain output is bit-identical to a fresh chain");
}

void test_latency()
{
    EffectChain chain;
    FirEqualizerConfig eq = eq_config();
    eq.tap_count = 2047;
    MasterLimiterConfig lim = limiter_config();
    lim.lookahead_ms = 10.0;
    static_cast<void>(chain.equalizer().set_config(eq));
    static_cast<void>(chain.limiter().set_config(lim));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));

    const bool total = chain.latency_samples() == 1023U + 480U;
    static_cast<void>(chain.set_bypassed(EffectStage::equalizer, true));
    const bool no_eq = chain.latency_samples() == 480U;
    static_cast<void>(chain.set_bypassed(EffectStage::equalizer, false));
    static_cast<void>(chain.set_bypassed(EffectStage::limiter, true));
    const bool no_lim = chain.latency_samples() == 1023U;
    static_cast<void>(chain.set_bypassed(EffectStage::limiter, false));
    static_cast<void>(chain.set_bypassed(EffectStage::reverb, true));
    const bool no_rev = chain.latency_samples() == 1503U;
    chain.set_global_bypass(true);
    const bool global = chain.latency_samples() == 0U
        && chain.stage_latency(EffectStage::equalizer) == 1023U;

    check(total && no_eq && no_lim && no_rev && global,
          "Latency: 2047 taps + 10 ms = 1503; minus bypassed stages; 0 under global bypass");
}

void test_rates_blocks_and_recovery()
{
    EffectChain chain;
    static_cast<void>(configure(chain));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));

    Signal l(kMaxFrames + 1);
    Signal r(kMaxFrames + 1);
    check(chain.accepts({l.data(), r.data(), kMaxFrames, kRate})
              && !chain.accepts({l.data(), r.data(), kMaxFrames, 44100})
              && !chain.accepts({l.data(), r.data(), kMaxFrames + 1, kRate}),
          "accepts() rejects wrong sample rate and oversized blocks");

    check(!chain.prepare(16000, kMaxFrames) && !chain.is_prepared()
              && chain.last_error() == ChainError::stage_failed
              && chain.failed_stage() == EffectStage::clarity
              && std::strcmp(chain.status(EffectStage::clarity).error, "sample rate invalid") == 0
              && !chain.accepts({l.data(), r.data(), 16, 16000}),
          "16 kHz fails at the Clarity stage with its own error; chain unprepared");

    check(!chain.prepare(384000, kMaxFrames) && chain.failed_stage() == EffectStage::reverb,
          "384 kHz fails at the Reverb stage (max 192 kHz)");

    ReverbConfig bright = reverb_config();
    bright.damping_frequency_hz = 20000.0;
    static_cast<void>(chain.reverb().set_config(bright));
    check(!chain.prepare(44100, kMaxFrames) && chain.failed_stage() == EffectStage::reverb
              && std::strcmp(chain.status(EffectStage::reverb).error,
                             to_string(ReverbError::damping_above_limit)) == 0,
          "Reverb damping 20 kHz at 44.1 kHz fails at the Reverb stage");

    static_cast<void>(chain.reverb().set_config(reverb_config()));
    check(chain.prepare(44100, kMaxFrames) && chain.is_prepared()
              && chain.last_error() == ChainError::none,
          "Recovery: fixing the configuration and preparing again succeeds");

    check(chain.prepare(22050, kMaxFrames) && chain.prepare(192000, kMaxFrames),
          "Chain supports the 22.05 .. 192 kHz intersection of all effects");

    // Consecutive irregular blocks vs one block size.
    EffectChain whole;
    EffectChain split;
    static_cast<void>(configure(whole));
    static_cast<void>(configure(split));
    static_cast<void>(whole.prepare(kRate, kMaxFrames));
    static_cast<void>(split.prepare(kRate, kMaxFrames));
    const Stereo in = program(20000);
    Stereo a = in;
    Stereo b = in;
    run(whole, a, {512});
    run(split, b, {1, 7, 512, 3, 100, 2, 255, 64});
    check(same(a, b), "Irregular block sizes bit-identical to 512-frame blocks");
}

void test_non_finite_and_extreme()
{
    EffectChain a;
    EffectChain b;
    static_cast<void>(configure(a));
    static_cast<void>(configure(b));
    static_cast<void>(a.prepare(kRate, kMaxFrames));
    static_cast<void>(b.prepare(kRate, kMaxFrames));

    Stereo dirty = program(9600);
    Stereo clean = dirty;
    for (const std::size_t i : {std::size_t{10}, std::size_t{2000}, std::size_t{7000}}) {
        dirty.left[i] = std::numeric_limits<float>::quiet_NaN();
        dirty.right[i + 1] = std::numeric_limits<float>::infinity();
        dirty.left[i + 2] = -std::numeric_limits<float>::infinity();
        clean.left[i] = 0.0F;
        clean.right[i + 1] = 0.0F;
        clean.left[i + 2] = 0.0F;
    }
    run(a, dirty);
    run(b, clean);
    check(finite(dirty) && same(dirty, clean),
          "Non-finite input: finite output, bit-identical to processing zeros");

    EffectChain hot;
    static_cast<void>(configure(hot));
    static_cast<void>(hot.prepare(kRate, kMaxFrames));
    Stereo extreme{noise(9600, 3, 1.0e30F), noise(9600, 4, 1.0e30F)};
    for (std::size_t i = 0; i < 1000; ++i) {
        extreme.left[i] = (i % 2 == 0) ? std::numeric_limits<float>::max()
                                       : -std::numeric_limits<float>::max();
        extreme.right[i] = extreme.left[i];
    }
    run(hot, extreme);
    const double c = hot.limiter().ceiling_linear();
    check(finite(extreme) && peak(extreme) <= c * (1.0 + 1e-6),
          "Extreme input (+/-FLT_MAX, 1e30): finite output within the ceiling");
}

void test_ceiling()
{
    EffectChain chain;
    FirEqualizerConfig eq;
    eq.bands = {{2000.0, 12.0, 2.0}, {80.0, 10.0, 1.5}};
    ClarityConfig clarity;
    clarity.intensity = 1.0;
    clarity.presence_boost_db = 6.0;
    clarity.detail_boost_db = 4.0;
    clarity.masking_sensitivity = 1.0;
    DifferentialSurroundConfig surround;
    surround.width = 2.0;
    surround.depth = 1.0;
    ReverbConfig reverb;
    reverb.wet = 1.0;
    reverb.dry = 1.0;
    reverb.stereo_width = 2.0;
    MasterLimiterConfig lim;
    lim.ceiling_db = -0.3;
    static_cast<void>(chain.equalizer().set_config(eq));
    static_cast<void>(chain.clarity().set_config(clarity));
    static_cast<void>(chain.surround().set_config(surround));
    static_cast<void>(chain.reverb().set_config(reverb));
    static_cast<void>(chain.limiter().set_config(lim));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));

    Stereo io = program(5U * kRate, 0.9F);
    const double in_peak = peak(io);
    run(chain, io);
    const double c = chain.limiter().ceiling_linear();
    const double out_peak = peak(io);
    std::printf("[INFO] Hot chain (EQ +12 dB, clarity max, width 2, reverb wet 1): input peak "
                "%.3f, output peak %.6f, ceiling %.6f\n", in_peak, out_peak, c);
    check(out_peak <= c * (1.0 + 1e-6) && finite(io),
          "Final output never exceeds the limiter ceiling (5 s hot programme)");
}

} // namespace

int main()
{
    test_default_chain();
    test_matches_reference_and_order();
    test_stage_bypass();
    test_bypass_transitions();
    test_global_bypass();
    test_reset();
    test_latency();
    test_rates_blocks_and_recovery();
    test_non_finite_and_extreme();
    test_ceiling();

    return ciayn::test::finish("CiAYN EffectChain");
}
