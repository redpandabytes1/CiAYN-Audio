// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/audio_processor_chain.hpp>

#include "test_check.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

using ciayn::dsp::AudioBlock;
using ciayn::dsp::AudioProcessor;
using ciayn::dsp::AudioProcessorChain;
using ciayn::dsp::ChainError;
using ciayn::test::check;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kMaxFrames = 64;

// y = x + c. No reset(), latency_samples() or last_error().
class AddConstant final : public AudioProcessor {
public:
    explicit AddConstant(float c) noexcept : c_(c) {}

private:
    void do_process(const AudioBlock& block) noexcept override
    {
        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            block.left_channel[i] += c_;
            block.right_channel[i] += c_;
        }
    }

    float c_;
};

// y = k x. No optional members.
class Scale final : public AudioProcessor {
public:
    explicit Scale(float k) noexcept : k_(k) {}

private:
    void do_process(const AudioBlock& block) noexcept override
    {
        for (std::uint32_t i = 0; i < block.frame_count; ++i) {
            block.left_channel[i] *= k_;
            block.right_channel[i] *= k_;
        }
    }

    float k_;
};

enum class TestError { none, forced_failure };

const char* to_string(TestError e) noexcept
{
    return e == TestError::none ? "none" : "forced failure";
}

// Counts processed frames; has reset(), latency_samples() and last_error().
// Optionally fails preparation.
class Counter final : public AudioProcessor {
public:
    explicit Counter(std::uint32_t latency = 0) noexcept : latency_(latency) {}

    void reset() noexcept
    {
        frames_ = 0;
        ++resets_;
    }

    std::uint32_t latency_samples() const noexcept { return latency_; }
    TestError last_error() const noexcept { return error_; }

    void set_fail(bool fail) noexcept { fail_ = fail; }
    std::uint64_t frames() const noexcept { return frames_; }
    int resets() const noexcept { return resets_; }
    int prepares() const noexcept { return prepares_; }

    // Records the first input sample seen.
    float first_seen() const noexcept { return first_seen_; }

private:
    bool on_prepare(std::uint32_t, std::uint32_t) override
    {
        ++prepares_;
        error_ = fail_ ? TestError::forced_failure : TestError::none;
        return !fail_;
    }

    void do_process(const AudioBlock& block) noexcept override
    {
        if (frames_ == 0 && block.frame_count > 0)
            first_seen_ = block.left_channel[0];
        frames_ += block.frame_count;
    }

    std::uint32_t latency_;
    std::uint64_t frames_{0};
    int resets_{0};
    int prepares_{0};
    bool fail_{false};
    TestError error_{TestError::none};
    float first_seen_{-1.0F};
};

struct Buffers {
    std::vector<float> left;
    std::vector<float> right;

    explicit Buffers(std::uint32_t frames, float value = 0.25F)
        : left(frames, value), right(frames, -value)
    {
    }

    AudioBlock block(std::uint32_t rate = kRate) noexcept
    {
        return {left.data(), right.data(), static_cast<std::uint32_t>(left.size()), rate};
    }
};

void test_empty_chain()
{
    AudioProcessorChain chain;
    check(chain.stage_count() == 0 && chain.prepare(kRate, kMaxFrames)
              && chain.latency_samples() == 0 && chain.last_error() == ChainError::none,
          "Empty chain prepares with zero latency");

    Buffers b(kMaxFrames);
    for (std::uint32_t i = 0; i < kMaxFrames; ++i)
        b.left[i] = static_cast<float>(i) * 0.01F;
    const Buffers original = b;
    const AudioBlock block = b.block();
    check(chain.accepts(block), "Empty chain accepts a valid block");
    chain.process(block);
    check(b.left == original.left && b.right == original.right,
          "Empty chain is a bit-exact pass-through");
}

void test_add_stage_rules()
{
    AudioProcessorChain chain;
    std::array<Scale, AudioProcessorChain::max_stages + 1> scales{
        Scale(1.0F), Scale(1.0F), Scale(1.0F), Scale(1.0F), Scale(1.0F),
        Scale(1.0F), Scale(1.0F), Scale(1.0F), Scale(1.0F)};

    bool added = true;
    for (std::size_t i = 0; i < AudioProcessorChain::max_stages; ++i)
        added = added && chain.add_stage(scales[i], "scale");
    check(added && chain.stage_count() == AudioProcessorChain::max_stages,
          "Chain accepts up to max_stages stages");
    check(!chain.add_stage(scales[AudioProcessorChain::max_stages], "extra"),
          "Adding beyond capacity is rejected");

    AudioProcessorChain dup;
    Scale s(2.0F);
    check(dup.add_stage(s, "a") && !dup.add_stage(s, "again") && dup.stage_count() == 1,
          "The same processor cannot be added twice");

    Scale t(3.0F);
    check(dup.prepare(kRate, kMaxFrames) && !dup.add_stage(t, "late") && dup.stage_count() == 1,
          "add_stage() is rejected once the chain is prepared");
}

void test_order()
{
    AddConstant add1(1.0F);
    Scale twice1(2.0F);
    AudioProcessorChain add_then_scale;
    static_cast<void>(add_then_scale.add_stage(add1, "add"));
    static_cast<void>(add_then_scale.add_stage(twice1, "scale"));

    AddConstant add2(1.0F);
    Scale twice2(2.0F);
    AudioProcessorChain scale_then_add;
    static_cast<void>(scale_then_add.add_stage(twice2, "scale"));
    static_cast<void>(scale_then_add.add_stage(add2, "add"));

    static_cast<void>(add_then_scale.prepare(kRate, kMaxFrames));
    static_cast<void>(scale_then_add.prepare(kRate, kMaxFrames));

    Buffers a(4, 0.5F);
    Buffers b(4, 0.5F);
    add_then_scale.process(a.block());
    scale_then_add.process(b.block());
    check(a.left[0] == 3.0F && b.left[0] == 2.0F,
          "Stages run in insertion order ((x+1)*2 = 3 vs 2x+1 = 2 for x = 0.5)");

    const auto st = add_then_scale.status(0);
    check(std::strcmp(st.name, "add") == 0 && st.prepared && !st.bypassed
              && st.latency_samples == 0 && std::strcmp(st.error, "none") == 0,
          "Stage without optional members reports name, prepared, latency 0, no error");
}

void test_failure_and_recovery()
{
    AddConstant add(1.0F);
    Counter failing;
    Counter after;
    failing.set_fail(true);

    AudioProcessorChain chain;
    static_cast<void>(chain.add_stage(add, "add"));
    static_cast<void>(chain.add_stage(failing, "failing"));
    static_cast<void>(chain.add_stage(after, "after"));

    Buffers b(kMaxFrames);
    check(!chain.prepare(kRate, kMaxFrames) && !chain.is_prepared()
              && chain.last_error() == ChainError::stage_failed && chain.failed_stage() == 1
              && !chain.accepts(b.block()),
          "Stage failure: chain unprepared, failed stage index recorded, blocks rejected");
    check(std::strcmp(chain.status(1).error, "forced failure") == 0 && !chain.status(1).prepared
              && after.prepares() == 0,
          "Failed stage reports its own error; later stages are not prepared");

    failing.set_fail(false);
    check(chain.prepare(kRate, kMaxFrames) && chain.is_prepared()
              && chain.last_error() == ChainError::none
              && chain.failed_stage() == AudioProcessorChain::no_stage
              && after.is_prepared() && chain.accepts(b.block()),
          "After fixing the fault, prepare() succeeds and every stage is prepared");

    check(!chain.prepare(0, kMaxFrames) && !chain.is_prepared()
              && !chain.prepare(kRate, 0),
          "Zero sample rate or max frames fails preparation");
}

void test_bypass_latency_reset()
{
    Counter c1(10);
    Counter c2(20);
    Counter c3(5);
    AudioProcessorChain chain;
    static_cast<void>(chain.add_stage(c1, "c1"));
    static_cast<void>(chain.add_stage(c2, "c2"));
    static_cast<void>(chain.add_stage(c3, "c3"));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));

    check(chain.latency_samples() == 35 && chain.stage_latency(1) == 20,
          "Latency is the sum of stage latencies (10 + 20 + 5)");

    Buffers b(32);
    chain.process(b.block());

    check(chain.set_bypassed(1, true) && chain.is_bypassed(1) && chain.latency_samples() == 15
              && chain.stage_latency(1) == 20 && chain.status(1).bypassed,
          "Bypassed stage is excluded from latency; stage_latency() unaffected");

    chain.process(b.block());
    check(c1.frames() == 64 && c2.frames() == 32 && c3.frames() == 64,
          "Bypassed stage does not advance; others do");

    check(chain.set_bypassed(1, false), "Stage re-enabled");
    chain.process(b.block());
    check(c2.frames() == 64, "Re-enabled stage resumes its frozen state");

    chain.set_global_bypass(true);
    Buffers nan(8);
    nan.left[0] = std::numeric_limits<float>::quiet_NaN();
    chain.process(nan.block());
    check(chain.latency_samples() == 0 && c1.frames() == 96 && c3.frames() == 96
              && std::isnan(nan.left[0]),
          "Global bypass: latency 0, no stage advances, buffers untouched (NaN kept)");
    chain.set_global_bypass(false);

    static_cast<void>(chain.set_bypassed(2, true));
    chain.reset();
    check(c1.frames() == 0 && c2.frames() == 0 && c3.frames() == 0 && c3.resets() == 1,
          "reset() resets every stage, bypassed ones included");

    chain.process(b.block());
    check(chain.reset_stage(0) && c1.frames() == 0 && c2.frames() == 32 && c1.resets() == 2,
          "reset_stage() restarts only that stage");

    check(!chain.set_bypassed(3, true) && !chain.is_bypassed(3) && !chain.reset_stage(3)
              && chain.stage_latency(3) == 0 && std::strcmp(chain.status(3).name, "") == 0,
          "Invalid stage indices are rejected safely");
}

void test_sanitisation_and_contract()
{
    Counter probe;
    Scale unit(1.0F);
    AudioProcessorChain chain;
    static_cast<void>(chain.add_stage(probe, "probe"));
    static_cast<void>(chain.add_stage(unit, "unit"));
    static_cast<void>(chain.prepare(kRate, kMaxFrames));

    Buffers b(4);
    b.left[0] = std::numeric_limits<float>::quiet_NaN();
    b.right[1] = std::numeric_limits<float>::infinity();
    b.left[2] = -std::numeric_limits<float>::infinity();
    chain.process(b.block());
    check(probe.first_seen() == 0.0F && b.left[0] == 0.0F && b.right[1] == 0.0F
              && b.left[2] == 0.0F && b.left[3] == 0.25F,
          "Non-finite samples are replaced by 0 before the first stage");

    Buffers big(kMaxFrames + 1);
    check(!chain.accepts(big.block()) && !chain.accepts(b.block(44100))
              && chain.accepts(b.block()),
          "accepts() rejects oversized blocks and wrong sample rates");
}

} // namespace

int main()
{
    test_empty_chain();
    test_add_stage_rules();
    test_order();
    test_failure_and_recovery();
    test_bypass_latency_reset();
    test_sanitisation_and_contract();

    return ciayn::test::finish("CiAYN AudioProcessorChain");
}
