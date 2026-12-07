// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace ciayn::dsp {

enum class ChainError {
    none,
    stage_failed,   // a stage's prepare() returned false (see failed_stage())
};

[[nodiscard]]
const char* to_string(ChainError error) noexcept;

// Status of one stage, for diagnostics and user interfaces.
struct StageStatus {
    const char* name{""};
    bool prepared{false};
    bool bypassed{false};
    std::uint32_t latency_samples{0};
    const char* error{"none"};   // the stage's own last_error() text
};

// Fixed-capacity, non-owning chain of AudioProcessors (v1).
//
// The chain is itself an AudioProcessor: prepare() prepares every stage
// with the same sample rate and max frames, accepts() is the standard
// contract, and process() runs the stages in insertion order on the same
// planar stereo block, in place.
//
// process():
//   1. Global bypass: return immediately (buffers untouched; no stage
//      state advances).
//   2. Non-finite input samples are replaced by 0 (once, at chain entry).
//   3. Each non-bypassed stage processes the block. A bypassed stage is
//      skipped: its state is frozen, and re-enabling it resumes that state.
//
// Real-time safety: process() performs no allocation, locking, I/O or
// logging. Stages are stored in a fixed std::array.
//
// Threading (v1): add_stage(), set_bypassed(), set_global_bypass(),
// prepare(), reset() and reset_stage() are control-thread operations that
// must only be called while processing is stopped. Live bypass changes while
// the audio callback runs are NOT supported in v1.
//
// Ownership: the chain does not own its stages. Each stage must outlive the
// chain (or at least its last use). Stages must not be prepared
// individually after being added: prepare the chain instead.
class AudioProcessorChain final : public AudioProcessor {
public:
    static constexpr std::size_t max_stages = 8;
    static constexpr std::size_t no_stage = std::numeric_limits<std::size_t>::max();

    AudioProcessorChain() = default;

    // Appends a stage. Fails (returns false) if the chain is prepared, full,
    // or already contains this processor. reset(), latency_samples() and
    // last_error() of T are used when present.
    template <typename T>
    [[nodiscard]]
    bool add_stage(T& processor, const char* name) noexcept
    {
        Stage stage;
        stage.processor = &processor;
        stage.name = name;
        stage.reset = [](AudioProcessor& p) noexcept {
            if constexpr (requires(T& t) { t.reset(); })
                static_cast<T&>(p).reset();
        };
        stage.latency = [](const AudioProcessor& p) noexcept -> std::uint32_t {
            if constexpr (requires(const T& t) { t.latency_samples(); })
                return static_cast<const T&>(p).latency_samples();
            else
                return 0U;
        };
        stage.error_text = [](const AudioProcessor& p) noexcept -> const char* {
            if constexpr (requires(const T& t) { to_string(t.last_error()); })
                return to_string(static_cast<const T&>(p).last_error());
            else
                return "none";
        };
        return append(stage);
    }

    [[nodiscard]]
    std::size_t stage_count() const noexcept { return count_; }

    // Per-stage bypass (state frozen while bypassed). Processing must be
    // stopped. Returns false for an invalid index.
    bool set_bypassed(std::size_t index, bool bypassed) noexcept;

    [[nodiscard]]
    bool is_bypassed(std::size_t index) const noexcept;

    // Global bypass: process() leaves the block untouched. Processing must
    // be stopped.
    void set_global_bypass(bool bypassed) noexcept { global_bypass_ = bypassed; }

    [[nodiscard]]
    bool global_bypass() const noexcept { return global_bypass_; }

    // Resets every stage (bypassed ones included). Processing must be stopped.
    void reset() noexcept;

    // Restarts one stage with fresh state. Processing must be stopped.
    bool reset_stage(std::size_t index) noexcept;

    // Sum of the latencies of non-bypassed stages; 0 under global bypass.
    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept;

    // Latency of one stage, regardless of bypass; 0 for an invalid index.
    [[nodiscard]]
    std::uint32_t stage_latency(std::size_t index) const noexcept;

    [[nodiscard]]
    StageStatus status(std::size_t index) const noexcept;

    // Result of the most recent prepare() that reached stage preparation
    // (a zero sample rate or max frames is rejected by AudioProcessor first).
    [[nodiscard]]
    ChainError last_error() const noexcept { return last_error_; }

    // Index of the stage whose prepare() failed, or no_stage.
    [[nodiscard]]
    std::size_t failed_stage() const noexcept { return failed_stage_; }

private:
    struct Stage {
        AudioProcessor* processor{nullptr};
        const char* name{""};
        bool bypassed{false};
        void (*reset)(AudioProcessor&) noexcept {nullptr};
        std::uint32_t (*latency)(const AudioProcessor&) noexcept {nullptr};
        const char* (*error_text)(const AudioProcessor&) noexcept {nullptr};
    };

    bool append(const Stage& stage) noexcept;

    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    std::array<Stage, max_stages> stages_{};
    std::size_t count_{0};
    bool global_bypass_{false};
    ChainError last_error_{ChainError::none};
    std::size_t failed_stage_{no_stage};
};

} // namespace ciayn::dsp
