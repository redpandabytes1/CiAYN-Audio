// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/gain_processor.hpp>

#include "test_check.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::AudioProcessor;
using ciayn::dsp::GainProcessor;
using ciayn::test::check;

// Deterministic configuration: 1000 Hz * 10 ms = 10-sample ramps.
constexpr std::uint32_t kRate = 1000;
constexpr double kRampSeconds = 0.010;
constexpr std::uint32_t kRampSamples = 10;
constexpr std::uint32_t kFrames = 16;

using Buffer = std::array<float, kFrames>;

bool near(float a, float b) noexcept
{
    return std::fabs(a - b) <= 1.0e-5F;
}

Buffer filled(float value)
{
    Buffer b{};
    b.fill(value);
    return b;
}

// Caller-side validation once, then processing through the interface.
bool run(AudioProcessor& processor, Buffer& left, Buffer& right)
{
    const AudioBlock block{left.data(), right.data(), kFrames, kRate};

    if (!processor.accepts(block))
        return false;

    processor.process(block);
    return true;
}

void test_preparation_and_acceptance()
{
    GainProcessor gain(kRampSeconds);

    check(gain.target_gain() == 1.0F && !gain.is_prepared(),
          "Gain starts at unity, unprepared");

    std::cout << "[INFO] Gain parameter lock-free at runtime: "
              << (gain.parameters_lock_free() ? "yes" : "no") << '\n';
    check(gain.parameters_lock_free(), "Gain parameter is lock-free");

    Buffer left{};
    Buffer right{};

    check(!gain.accepts({left.data(), right.data(), kFrames, kRate}),
          "Unprepared gain processor accepts no blocks");

    check(gain.prepare(kRate, kFrames) && gain.is_prepared(),
          "Gain processor prepares");

    check(gain.accepts({left.data(), right.data(), kFrames, kRate}),
          "Matching block accepted");

    check(!gain.accepts({left.data(), right.data(), kFrames, 44100}),
          "Mismatched sample rate rejected");

    check(!gain.accepts({left.data(), right.data(), kFrames + 1, kRate}),
          "Block exceeding max_frames rejected");
}

void test_invalid_preparation()
{
    GainProcessor negative(-0.5);
    check(!negative.prepare(kRate, kFrames) && !negative.is_prepared(),
          "Negative ramp duration fails preparation");

    GainProcessor nan(std::numeric_limits<double>::quiet_NaN());
    check(!nan.prepare(kRate, kFrames) && !nan.is_prepared(),
          "NaN ramp duration fails preparation");

    Buffer left{};
    Buffer right{};
    check(!nan.accepts({left.data(), right.data(), kFrames, kRate}),
          "Failed preparation accepts no blocks");

    GainProcessor gain(kRampSeconds);
    check(!gain.prepare(0, kFrames) && !gain.prepare(kRate, 0),
          "Zero sample rate or max frames fails preparation");
}

void test_unity_passthrough()
{
    GainProcessor gain(kRampSeconds);
    static_cast<void>(gain.prepare(kRate, kFrames));

    Buffer left{};
    Buffer right{};
    for (std::size_t i = 0; i < kFrames; ++i) {
        left[i] = static_cast<float>(i) * 0.1F - 0.5F;
        right[i] = 0.75F - static_cast<float>(i) * 0.05F;
    }
    const Buffer left_in = left;
    const Buffer right_in = right;

    check(run(gain, left, right) && left == left_in && right == right_in,
          "Unity gain leaves both channels bit-identical");
}

void test_stereo_ramp()
{
    GainProcessor gain(kRampSeconds);
    static_cast<void>(gain.prepare(kRate, kFrames));

    check(gain.set_gain(0.5F) && gain.target_gain() == 0.5F,
          "Gain update accepted");

    // Different inputs per channel: right is always twice left.
    Buffer left = filled(1.0F);
    Buffer right = filled(2.0F);

    if (!run(gain, left, right)) {
        check(false, "Stereo ramp block accepted");
        return;
    }

    bool same_gain = true;
    bool trajectory = true;
    for (std::uint32_t k = 0; k < kFrames; ++k) {
        same_gain = same_gain && right[k] == 2.0F * left[k];

        const float expected = k + 1 < kRampSamples
            ? 1.0F - 0.05F * static_cast<float>(k + 1)
            : 0.5F;
        trajectory = trajectory && near(left[k], expected);
    }

    check(same_gain, "Left and right receive identical gain per sample");
    check(trajectory, "Gain ramps linearly from 1.0 to 0.5");
    check(left[kRampSamples - 1] == 0.5F && left[kFrames - 1] == 0.5F,
          "Gain reaches 0.5 exactly at end of ramp and holds");
}

void test_update_across_blocks()
{
    GainProcessor gain(kRampSeconds);
    static_cast<void>(gain.prepare(kRate, kFrames));
    static_cast<void>(gain.set_gain(0.5F));

    Buffer left = filled(1.0F);
    Buffer right = filled(1.0F);
    static_cast<void>(run(gain, left, right));

    // New parameter value between blocks.
    check(gain.set_gain(2.0F), "Second gain update accepted");

    left = filled(1.0F);
    right = filled(1.0F);
    static_cast<void>(run(gain, left, right));

    bool rising = true;
    for (std::uint32_t k = 1; k < kFrames; ++k)
        rising = rising && left[k] >= left[k - 1] && left[k] <= 2.0F;

    check(near(left[0], 0.65F) && rising && left[kFrames - 1] == 2.0F,
          "Update ramps from previous gain to new gain without jump");
}

void test_zero_gain()
{
    GainProcessor gain(kRampSeconds);
    static_cast<void>(gain.prepare(kRate, kFrames));
    static_cast<void>(gain.set_gain(0.0F));

    Buffer left = filled(1.0F);
    Buffer right = filled(-1.0F);
    static_cast<void>(run(gain, left, right));

    bool fading = true;
    for (std::uint32_t k = 1; k < kFrames; ++k)
        fading = fading && left[k] <= left[k - 1] && left[k] >= 0.0F;

    bool silent = true;
    for (std::uint32_t k = kRampSamples - 1; k < kFrames; ++k)
        silent = silent && left[k] == 0.0F && right[k] == 0.0F;

    check(fading, "Fade to zero is monotonic and never negative");
    check(silent, "Zero gain produces exact silence after ramp");

    left = filled(0.3F);
    right = filled(0.3F);
    static_cast<void>(run(gain, left, right));
    check(left == filled(0.0F) && right == filled(0.0F),
          "Zero gain stays silent on subsequent blocks");
}

void test_invalid_gain()
{
    GainProcessor gain(kRampSeconds);
    static_cast<void>(gain.prepare(kRate, kFrames));
    static_cast<void>(gain.set_gain(0.8F));

    constexpr float inf = std::numeric_limits<float>::infinity();

    check(!gain.set_gain(-1.0F)
              && !gain.set_gain(-0.001F)
              && !gain.set_gain(std::numeric_limits<float>::quiet_NaN())
              && !gain.set_gain(inf)
              && !gain.set_gain(-inf),
          "Negative and non-finite gains rejected");

    check(gain.target_gain() == 0.8F,
          "Rejected gains leave target unchanged");
}

void test_gain_set_before_prepare()
{
    GainProcessor gain(kRampSeconds);
    static_cast<void>(gain.set_gain(0.25F));
    static_cast<void>(gain.prepare(kRate, kFrames));

    Buffer left = filled(1.0F);
    Buffer right = filled(1.0F);
    static_cast<void>(run(gain, left, right));

    check(left == filled(0.25F) && right == filled(0.25F),
          "Gain set before prepare applies from first sample");
}

} // namespace

int main()
{
    test_preparation_and_acceptance();
    test_invalid_preparation();
    test_unity_passthrough();
    test_stereo_ramp();
    test_update_across_blocks();
    test_zero_gain();
    test_invalid_gain();
    test_gain_set_before_prepare();

    return ciayn::test::finish("CiAYN GainProcessor");
}
