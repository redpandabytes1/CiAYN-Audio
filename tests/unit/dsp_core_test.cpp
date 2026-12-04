#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <iostream>

namespace {

class TestScaleProcessor final : public ciayn::dsp::AudioProcessor {
public:
    explicit TestScaleProcessor(float scale) noexcept
        : scale_(scale)
    {
    }

    void process(ciayn::dsp::AudioBlock& block) noexcept override
    {
        if (!block.is_valid())
            return;

        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            block.left_channel[i] *= scale_;
            block.right_channel[i] *= scale_;
        }
    }

private:
    float scale_;
};

bool approximately_equal(float a, float b) noexcept
{
    constexpr float tolerance = 0.00001F;
    return std::fabs(a - b) <= tolerance;
}

int fail(const char* message)
{
    std::cerr << "[FAIL] " << message << '\n';
    return 1;
}

} // namespace

int main()
{
    using ciayn::dsp::AudioBlock;

    std::array<float, 4> left{
        1.0F, 2.0F, 3.0F, 4.0F
    };

    std::array<float, 4> right{
        5.0F, 6.0F, 7.0F, 8.0F
    };

    // Test 1: AudioBlock validation.
    AudioBlock block{
        left.data(),
        right.data(),
        4,
        48000
    };

    if (!block.is_valid())
        return fail("Valid stereo audio block rejected");

    std::cout << "[PASS] Valid stereo audio block\n";

    // Test 2: AudioProcessor interface and actual processing.
    TestScaleProcessor processor(0.5F);

    processor.process(block);

    constexpr std::array<float, 4> expected_left{
        0.5F, 1.0F, 1.5F, 2.0F
    };

    constexpr std::array<float, 4> expected_right{
        2.5F, 3.0F, 3.5F, 4.0F
    };

    for (std::size_t i = 0; i < left.size(); ++i) {
        if (!approximately_equal(left[i], expected_left[i]))
            return fail("Left channel processing mismatch");

        if (!approximately_equal(right[i], expected_right[i]))
            return fail("Right channel processing mismatch");
    }

    std::cout << "[PASS] Stereo processing through AudioProcessor\n";

    // Test 3: Missing channel must invalidate the block.
    AudioBlock missing_channel{
        nullptr,
        right.data(),
        4,
        48000
    };

    if (missing_channel.is_valid())
        return fail("Block with missing channel was accepted");

    std::cout << "[PASS] Missing channel validation\n";

    // Test 4: Zero frames must invalidate the block.
    AudioBlock zero_frames{
        left.data(),
        right.data(),
        0,
        48000
    };

    if (zero_frames.is_valid())
        return fail("Block with zero frames was accepted");

    std::cout << "[PASS] Zero-frame validation\n";

    // Test 5: Invalid sample rate must invalidate the block.
    AudioBlock invalid_rate{
        left.data(),
        right.data(),
        4,
        0
    };

    if (invalid_rate.is_valid())
        return fail("Block with zero sample rate was accepted");

    std::cout << "[PASS] Sample-rate validation\n";

    std::cout << "\nAll CiAYN DSP core tests passed.\n";

    return 0;
}
