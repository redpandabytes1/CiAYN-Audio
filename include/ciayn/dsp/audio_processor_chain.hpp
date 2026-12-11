// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/param_ramp.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace ciayn::dsp {

enum class ChainError {
    none,
    stage_failed,   // a stage's prepare() returned false (see failed_stage())
};

[[nodiscard]]
const char* to_string(ChainError error) noexcept;

// Live ON/OFF state of one stage (v1.1 effect switches).
//   on           the stage processes (the v1 path, unchanged)
//   off          the stage is skipped; its input passes through a
//                compensation delay equal to the stage's latency
//   turning_on   re-armed and warming up (the output is still the
//                compensated dry signal), then crossfading dry -> processed
//   turning_off  crossfading processed -> compensated dry
enum class StageState : std::uint8_t { on, off, turning_on, turning_off };

[[nodiscard]]
const char* to_string(StageState state) noexcept;

// Crossfade of a stage switch: 20 ms in total, a C1-smooth S-curve made
// of a 15 ms linear ramp followed by a 5 ms moving average. The curve has
// no slope discontinuity, also when a switch is reversed mid-way, which
// keeps the HF splatter of the crossfade far below audibility.
inline constexpr double stage_switch_ramp_ms = 20.0;
inline constexpr double stage_switch_linear_ms = 15.0;
inline constexpr double stage_switch_smooth_ms = 5.0;

// Status of one stage, for diagnostics and user interfaces.
struct StageStatus {
    const char* name{""};
    bool prepared{false};
    bool bypassed{false};
    std::uint32_t latency_samples{0};
    const char* error{"none"};   // the stage's own last_error() text
    bool enabled{true};          // configured switch state
    // state: published by the audio thread at the end of each block
    StageState state{StageState::on};
};

// Fixed-capacity, non-owning chain of AudioProcessors.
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
//      A switched-off stage (live switch, v1.1) is replaced by its
//      compensation delay, so the chain latency does not change.
//
// Real-time safety: process() performs no allocation, locking, I/O or
// logging. Stages are stored in a fixed std::array; every switch buffer is
// allocated by prepare().
//
// Threading: add_stage(), set_bypassed(), set_enabled(),
// set_global_bypass(), prepare(), reset() and reset_stage() are
// control-thread operations that must only be called while processing is
// stopped. set_enabled_live() is the audio-thread (between blocks) way to
// switch a stage while processing runs.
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
    // or already contains this processor. reset(), latency_samples(),
    // last_error(), rearm_rt(), settle_rt() and warmup_frames() of T are
    // used when present.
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
        stage.rearm = [](AudioProcessor& p) noexcept {
            if constexpr (requires(T& t) { t.rearm_rt(); })
                static_cast<T&>(p).rearm_rt();
        };
        stage.settle = [](AudioProcessor& p) noexcept {
            if constexpr (requires(T& t) { t.settle_rt(); })
                static_cast<T&>(p).settle_rt();
        };
        stage.warmup = [](const AudioProcessor& p) noexcept -> std::uint32_t {
            if constexpr (requires(const T& t) { t.warmup_frames(); })
                return static_cast<const T&>(p).warmup_frames();
            else if constexpr (requires(const T& t) { t.latency_samples(); })
                return static_cast<const T&>(p).latency_samples();
            else
                return 0U;
        };
        return append(stage);
    }

    [[nodiscard]]
    std::size_t stage_count() const noexcept { return count_; }

    // Per-stage bypass (state frozen while bypassed; the stage's latency is
    // removed from the chain). Processing must be stopped. Returns false for
    // an invalid index.
    bool set_bypassed(std::size_t index, bool bypassed) noexcept;

    [[nodiscard]]
    bool is_bypassed(std::size_t index) const noexcept;

    // ---- Live stage switches (v1.1) ----------------------------------------
    //
    // Independent of set_bypassed(). A switched-off stage keeps the chain
    // latency constant: its input is delayed by the stage latency instead
    // of being processed.
    //
    // configure_enabled(): control thread, safe while processing runs. Only
    // records the configured state, which the next prepare() / reset()
    // starts from; the audio thread never reads it. Live changes go through
    // set_enabled_live(). Returns false for an invalid index.
    bool configure_enabled(std::size_t index, bool enabled) noexcept;

    // set_enabled(): control thread, processing stopped. Configures and
    // takes effect at once, without a transition (also before prepare()).
    // Returns false for an invalid index.
    bool set_enabled(std::size_t index, bool enabled) noexcept;

    // set_enabled_live(): audio thread between blocks (or while stopped).
    // Starts a click-free transition:
    //   off -> on : rearm_rt(), a warm-up of warmup_frames() frames during
    //               which the output stays the compensated dry signal, then
    //               a 20 ms S-curve crossfade dry -> processed;
    //   on  -> off: a 20 ms S-curve crossfade processed -> compensated dry,
    //               then the stage is skipped (settle_rt() once per block).
    // A request during a transition reverses it from the current crossfade
    // gain (no step and no new re-arm). Does not change the configured
    // state. Without prepare() only the live state changes. Bounded work,
    // no allocation.
    //
    // Protection stage (1.2, see set_protection_stage()): switching it off
    // from fully on is deferred while any other stage is fading out; it
    // stays fully on (processing, gain 1) and its own 20 ms fade-out starts
    // at the first block where no other stage is turning off. With no
    // other stage fading out, that is the next block, as for every other
    // stage. Switching it back on while deferred cancels the request
    // without any transition. Its state reads turning_off while deferred.
    bool set_enabled_live(std::size_t index, bool enabled) noexcept;

    // set_protection_stage(): control thread, processing stopped. Names the
    // stage that protects the output (EffectChain: the limiter) so that it
    // never fades out while another stage is still fading out: otherwise
    // the half-faded protection would pass part of a still-processed (and
    // possibly much louder) signal unprotected. no_stage (the default)
    // disables the rule. Returns false for an invalid index.
    bool set_protection_stage(std::size_t index) noexcept;

    // True while the protection stage's switch-off is deferred (audio
    // thread, or while stopped; for tests).
    [[nodiscard]]
    bool protection_off_deferred() const noexcept;

    // The configured state (control thread).
    [[nodiscard]]
    bool is_enabled(std::size_t index) const noexcept;

    // The live (requested) state (audio thread, or while stopped).
    [[nodiscard]]
    bool live_enabled(std::size_t index) const noexcept;

    // Audio-thread view (or while stopped).
    [[nodiscard]]
    StageState stage_state(std::size_t index) const noexcept;

    // Any thread: the state published at the end of the last block (or by
    // prepare() / set_enabled()).
    [[nodiscard]]
    StageState published_state(std::size_t index) const noexcept;

    // Audio-thread view (for tests): warm-up frames still to run, and the
    // crossfade gain of the processed signal used for the last frame
    // (1 = on, 0 = off).
    [[nodiscard]]
    std::uint32_t warmup_remaining(std::size_t index) const noexcept;
    [[nodiscard]]
    double switch_gain(std::size_t index) const noexcept;

    // Global bypass: process() leaves the block untouched. Processing must
    // be stopped.
    void set_global_bypass(bool bypassed) noexcept { global_bypass_ = bypassed; }

    [[nodiscard]]
    bool global_bypass() const noexcept { return global_bypass_; }

    // Resets every stage (bypassed ones included) and the switch delay
    // lines. Processing must be stopped.
    void reset() noexcept;

    // Restarts one stage with fresh state. Processing must be stopped.
    bool reset_stage(std::size_t index) noexcept;

    // Sum of the latencies of non-bypassed stages; 0 under global bypass.
    // Switched-off stages keep their (compensated) latency, so the sum does
    // not depend on the live switches.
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
        void (*rearm)(AudioProcessor&) noexcept {nullptr};
        void (*settle)(AudioProcessor&) noexcept {nullptr};
        std::uint32_t (*warmup)(const AudioProcessor&) noexcept {nullptr};
        bool configured{true};           // control thread (configure_enabled)
        // Live switch (audio thread after prepare()).
        bool enabled{true};
        StageState state{StageState::on};
        ParamRamp gain;                  // linear part of the crossfade gain
        double smoothed{1.0};            // the crossfade gain actually applied
        std::vector<double> smooth_ring; // moving average of `gain` (prepare())
        double smooth_sum{0.0};
        std::uint32_t smooth_pos{0};
        std::uint32_t smooth_settled{0}; // frames the linear part has been constant
        std::uint32_t warm_remaining{0};
        bool off_deferred{false};        // protection stage: switch-off waiting (1.2)
        // Compensation delay of the stage latency, fed in every state so it
        // always holds the most recent input.
        std::vector<float> comp_left;
        std::vector<float> comp_right;
        std::uint32_t comp_pos{0};
    };

    bool append(const Stage& stage) noexcept;

    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    // Feeds the block's input into the compensation ring. With output
    // pointers, the delayed signal is written there; otherwise in place.
    static void compensate(Stage& s, const AudioBlock& block, float* out_left,
                           float* out_right) noexcept;
    void process_transition(Stage& s, const AudioBlock& block) noexcept;
    // Sets the gain (and the smoother) to a constant, no transition.
    static void hold_gain(Stage& s, double g) noexcept;
    // Starts or reverses the linear part towards `target`; the moving
    // average keeps its history (C1 continuity).
    void move_gain(Stage& s, double target) noexcept;
    [[nodiscard]] double next_gain(Stage& s, bool warming) noexcept;
    void publish(std::size_t index) noexcept;
    // The state as reported: turning_off while a switch-off is deferred.
    [[nodiscard]] static StageState visible(const Stage& s) noexcept;
    // Block start: starts a deferred protection-stage fade-out once no
    // other stage is turning off.
    void start_deferred_protection() noexcept;

    std::array<Stage, max_stages> stages_{};
    std::array<std::atomic<std::uint8_t>, max_stages> published_{};
    std::size_t count_{0};
    bool global_bypass_{false};
    ChainError last_error_{ChainError::none};
    std::size_t failed_stage_{no_stage};
    std::size_t protection_stage_{no_stage};
    std::uint32_t switch_ramp_frames_{1};     // linear part
    std::uint32_t switch_smooth_frames_{1};   // moving average length
    // Scratch (prepare()): the compensated dry signal of a stage in transition.
    std::vector<float> dry_left_;
    std::vector<float> dry_right_;
};

} // namespace ciayn::dsp
