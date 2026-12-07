// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <type_traits>
#include <utility>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::AudioProcessor;

// ------------------------------------------------------------------
// Compile-time contract checks
// ------------------------------------------------------------------

// AudioBlock validation is usable in constant expressions.
static_assert(!AudioBlock{}.is_valid());

// process() is noexcept and takes a const block.
static_assert(noexcept(std::declval<AudioProcessor&>().process(
    std::declval<const AudioBlock&>())));

// The polymorphic base cannot be copied or moved (no slicing).
static_assert(!std::is_copy_constructible_v<AudioProcessor>);
static_assert(!std::is_copy_assignable_v<AudioProcessor>);
static_assert(!std::is_move_constructible_v<AudioProcessor>);
static_assert(!std::is_move_assignable_v<AudioProcessor>);
static_assert(std::has_virtual_destructor_v<AudioProcessor>);

// ------------------------------------------------------------------
// Test processors
// ------------------------------------------------------------------

// Scales both channels. Deliberately performs no validation in
// do_process(): the caller guarantees the preconditions.
class TestScaleProcessor final : public AudioProcessor {
public:
    explicit TestScaleProcessor(float scale) noexcept
        : scale_(scale)
    {
    }

    int prepare_calls() const noexcept { return prepare_calls_; }

private:
    bool on_prepare(std::uint32_t /*sample_rate*/,
                    std::uint32_t /*max_frames*/) override
    {
        ++prepare_calls_;
        return true;
    }

    void do_process(const AudioBlock& block) noexcept override
    {
        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            block.left_channel[i] *= scale_;
            block.right_channel[i] *= scale_;
        }
    }

    float scale_;
    int prepare_calls_{0};
};

// Rejects every configuration in on_prepare().
class RejectingProcessor final : public AudioProcessor {
private:
    bool on_prepare(std::uint32_t, std::uint32_t) override
    {
        return false;
    }

    void do_process(const AudioBlock&) noexcept override {}
};

// ------------------------------------------------------------------
// Minimal test harness
// ------------------------------------------------------------------

int failures = 0;

void check(bool condition, const char* name)
{
    if (condition) {
        std::cout << "[PASS] " << name << '\n';
    } else {
        std::cerr << "[FAIL] " << name << '\n';
        ++failures;
    }
}

bool approximately_equal(float a, float b) noexcept
{
    constexpr float tolerance = 0.00001F;
    return std::fabs(a - b) <= tolerance;
}

constexpr std::uint32_t kRate = 48000;

// ------------------------------------------------------------------
// AudioBlock validation
// ------------------------------------------------------------------

void test_block_validation()
{
    std::array<float, 4> left{};
    std::array<float, 4> right{};

    check(AudioBlock{left.data(), right.data(), 4, kRate}.is_valid(),
          "Valid stereo block accepted");

    check(!AudioBlock{nullptr, right.data(), 4, kRate}.is_valid(),
          "Null left channel rejected");

    check(!AudioBlock{left.data(), nullptr, 4, kRate}.is_valid(),
          "Null right channel rejected");

    check(!AudioBlock{nullptr, nullptr, 4, kRate}.is_valid(),
          "Both channels null rejected");

    check(!AudioBlock{left.data(), right.data(), 0, kRate}.is_valid(),
          "Zero frame count rejected");

    check(!AudioBlock{left.data(), right.data(), 4, 0}.is_valid(),
          "Zero sample rate rejected");

    check(!AudioBlock{left.data(), left.data(), 4, kRate}.is_valid(),
          "Identical left/right pointers rejected");
}

// ------------------------------------------------------------------
// AudioProcessor preparation
// ------------------------------------------------------------------

void test_prepare()
{
    TestScaleProcessor processor(1.0F);

    check(!processor.is_prepared(),
          "Processor starts unprepared");

    check(processor.prepare(kRate, 512)
              && processor.is_prepared()
              && processor.prepared_sample_rate() == kRate
              && processor.prepared_max_frames() == 512
              && processor.prepare_calls() == 1,
          "Successful preparation stores configuration");

    check(!processor.prepare(0, 512) && !processor.is_prepared(),
          "Zero sample rate rejected by prepare()");

    check(processor.prepare(kRate, 512),
          "Re-preparation after rejection succeeds");

    check(!processor.prepare(kRate, 0) && !processor.is_prepared(),
          "Zero max frames rejected by prepare()");

    check(processor.prepare_calls() == 2,
          "on_prepare() not called for invalid arguments");

    RejectingProcessor rejecting;
    check(!rejecting.prepare(kRate, 512) && !rejecting.is_prepared(),
          "Implementation rejection leaves processor unprepared");
}

// ------------------------------------------------------------------
// Processing preconditions (validated once by the caller)
// ------------------------------------------------------------------

void test_preconditions()
{
    std::array<float, 8> left{};
    std::array<float, 8> right{};

    TestScaleProcessor processor(1.0F);
    const AudioBlock block{left.data(), right.data(), 4, kRate};

    check(!processor.accepts(block),
          "Unprepared processor does not accept blocks");

    if (!processor.prepare(kRate, 4)) {
        check(false, "Preparation for precondition tests");
        return;
    }

    check(processor.accepts(block),
          "Block matching prepared configuration accepted");

    check(processor.accepts({left.data(), right.data(), 1, kRate}),
          "Block smaller than max_frames accepted");

    check(!processor.accepts({left.data(), right.data(), 5, kRate}),
          "Block exceeding max_frames rejected");

    check(!processor.accepts({left.data(), right.data(), 4, 44100}),
          "Block with mismatched sample rate rejected");

    check(!processor.accepts({left.data(), left.data(), 4, kRate}),
          "Structurally invalid block rejected");
}

// ------------------------------------------------------------------
// Stereo processing through the AudioProcessor interface
// ------------------------------------------------------------------

void test_processing()
{
    std::array<float, 4> left{1.0F, 2.0F, 3.0F, 4.0F};
    std::array<float, 4> right{5.0F, 6.0F, 7.0F, 8.0F};

    TestScaleProcessor concrete(0.5F);
    AudioProcessor& processor = concrete;   // exercise virtual dispatch

    if (!processor.prepare(kRate, 4)) {
        check(false, "Preparation for processing test");
        return;
    }

    const AudioBlock block{left.data(), right.data(), 4, kRate};

    // Caller-side validation, once, before entering process().
    if (!processor.accepts(block)) {
        check(false, "Processing block accepted");
        return;
    }

    processor.process(block);

    constexpr std::array<float, 4> expected_left{0.5F, 1.0F, 1.5F, 2.0F};
    constexpr std::array<float, 4> expected_right{2.5F, 3.0F, 3.5F, 4.0F};

    bool samples_ok = true;
    for (std::size_t i = 0; i < left.size(); ++i) {
        samples_ok = samples_ok
            && approximately_equal(left[i], expected_left[i])
            && approximately_equal(right[i], expected_right[i]);
    }

    check(samples_ok, "Stereo processing through AudioProcessor&");

    check(block.left_channel == left.data()
              && block.right_channel == right.data()
              && block.frame_count == 4
              && block.sample_rate == kRate,
          "Block metadata unchanged by processing");
}

} // namespace

int main()
{
    test_block_validation();
    test_prepare();
    test_preconditions();
    test_processing();

    if (failures != 0) {
        std::cerr << '\n' << failures << " CiAYN DSP core test(s) failed.\n";
        return 1;
    }

    std::cout << "\nAll CiAYN DSP core tests passed.\n";
    return 0;
}
