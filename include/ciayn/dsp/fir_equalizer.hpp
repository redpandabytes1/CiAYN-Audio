// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/fir_design.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ciayn::dsp {

// Stereo linear-phase FIR equalizer.
//
// - Coefficients are designed off the audio thread: in prepare(), or (M15)
//   by the control side's design worker for live updates. All processing
//   memory, including the three coefficient slots, is allocated in
//   prepare().
// - Left and right have independent filter histories, preserved across
//   consecutive blocks.
// - Latency (group delay) is latency_samples() = (taps - 1) / 2 samples
//   at every frequency.
//
// Threading
// ---------
// set_config(), config(), prepare() and reset() belong to the control
// thread. set_config() may run while audio is processing: it takes effect
// at the next prepare() (the audio thread never reads the configuration).
//
// Live coefficient exchange (M15): three coefficient slots
// ---------------------------------------------------------
// Each slot holds a full coefficient set of the prepared tap count, plus
// the bands/beta it was designed from, a generation and an atomic state:
//
//   state        owner / only writer       may read the data
//   FREE         control                    nobody
//   READY        control (data written)     control
//   PUBLISHED    audio (queued switch)      audio
//   ACTIVE       audio (current filter)     audio (and control, read-only)
//   FADING_OUT   audio (old filter, 20 ms)  audio
//   RETIRED      control may reclaim        nobody
//
// Control: FREE->READY (fill_slot: data, then generation++),
//          READY->PUBLISHED (publish_slot: release store, BEFORE the switch
//          command is pushed; revert with unpublish_slot if the push fails),
//          READY->FREE (release_slot: superseded), RETIRED->FREE (acquire,
//          in find_free_slot).
// Audio:   on eq_switch {slot, generation}: requires PUBLISHED and a
//          matching generation; PUBLISHED->ACTIVE, old ACTIVE->FADING_OUT;
//          after the 20 ms crossfade FADING_OUT->RETIRED (release).
// Slot data is written only in FREE/READY (control) and read by the audio
// thread only in PUBLISHED/ACTIVE/FADING_OUT, with release/acquire at both
// crossings, so no slot is ever written while in use or published.
// The control side publishes at most one slot at a time (can_publish()).
class FirEqualizer final : public AudioProcessor {
public:
    static constexpr int slot_count = 3;

    enum class SlotState : std::uint8_t { free, ready, published, active, fading_out, retired };

    explicit FirEqualizer(FirEqualizerConfig config = {});

    // Validates sample-rate-independent constraints. On error the stored
    // configuration is unchanged. Nyquist constraints are checked by
    // prepare(). Takes effect at the next prepare().
    [[nodiscard]]
    FirEqError set_config(FirEqualizerConfig config);

    // The stored configuration (applied at the next prepare()).
    [[nodiscard]]
    const FirEqualizerConfig& config() const noexcept { return config_.get(); }

    // Result of the most recent set_config() or prepare().
    [[nodiscard]]
    FirEqError last_error() const noexcept { return last_error_; }

    // Clears the filter histories (and any crossfade). Processing must be
    // stopped.
    void reset() noexcept;

    // Group delay in samples; 0 when unprepared.
    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept;

    // Prepared tap count; 0 when unprepared.
    [[nodiscard]]
    std::uint32_t prepared_taps() const noexcept { return taps_; }

    // Coefficients of the active slot (control thread / while stopped).
    [[nodiscard]]
    std::span<const float> coefficients() const noexcept;

    // Requested and realised response of the active coefficients.
    [[nodiscard]]
    ResponseReport measure_response(std::size_t num_points = 512) const;

    // ---- live slots: control thread ---------------------------------

    // A FREE slot (RETIRED ones are reclaimed first), or -1.
    [[nodiscard]] int find_free_slot() noexcept;

    // FREE -> READY: copies coefficients (must be prepared_taps() long)
    // and the design parameters, then increments the generation. Returns
    // false (and changes nothing) if the slot is not FREE or the size is
    // wrong.
    [[nodiscard]] bool fill_slot(int slot, std::span<const float> coefficients,
                                 const FirEqualizerConfig& design) noexcept;

    // READY -> FREE (a superseded design).
    void release_slot(int slot) noexcept;

    // True if no slot is PUBLISHED or FADING_OUT.
    [[nodiscard]] bool can_publish() const noexcept;

    // READY -> PUBLISHED (release). Returns the slot generation.
    std::uint32_t publish_slot(int slot) noexcept;

    // PUBLISHED -> READY: the switch command could not be queued.
    void unpublish_slot(int slot) noexcept;

    [[nodiscard]] SlotState slot_state(int slot) const noexcept;
    [[nodiscard]] std::uint32_t slot_generation(int slot) const noexcept;

    // Index of the ACTIVE slot (any thread; relaxed snapshot).
    [[nodiscard]] int active_slot() const noexcept
    {
        return active_pub_.load(std::memory_order_acquire);
    }

    // Diagnostics: switches refused by the audio thread (wrong state or
    // generation), attempted writes into non-FREE slots, slot reuses.
    [[nodiscard]] std::uint64_t rejected_switches() const noexcept
    {
        return rejected_switches_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t illegal_writes() const noexcept { return illegal_writes_; }
    [[nodiscard]] std::uint64_t slot_fills() const noexcept { return slot_fills_; }

    // ---- live: audio thread -------------------------------------------

    // eq_switch {slot, generation}: starts a 20 ms crossfade to the slot.
    void apply_live(const LiveUpdate& update) noexcept;

    // Audio-thread view: generation of the slot being faded in or active.
    [[nodiscard]] std::uint32_t active_generation() const noexcept;
    [[nodiscard]] bool crossfading() const noexcept { return fading_ >= 0; }

    // Stage switch hooks (audio thread, see AudioProcessorChain).
    // settle_rt(): while switched off, finishes a coefficient crossfade at
    // once so the slot pipeline never stalls. warmup_frames(): frames after
    // which the history holds only new input (taps - 1).
    void settle_rt() noexcept;
    [[nodiscard]] std::uint32_t warmup_frames() const noexcept
    {
        return taps_ > 0 ? taps_ - 1U : 0U;
    }

private:
    struct Channel {
        std::vector<float> history;
        std::uint32_t pos{0};
    };

    struct Slot {
        std::vector<float> coefficients;
        FirEqualizerConfig design;     // bands and beta (capacity reserved)
        std::uint32_t generation{0};
        std::atomic<SlotState> state{SlotState::free};
    };

    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    // Writes the input into the history ring and returns the new position.
    void push(Channel& channel, float input) const noexcept;
    float convolve(const Channel& channel, const float* h) const noexcept;

    ControlOwned<FirEqualizerConfig> config_;
    FirEqError last_error_{FirEqError::none};

    std::array<Slot, slot_count> slots_;
    std::uint32_t taps_{0};
    int active_{0};                       // audio thread
    int fading_{-1};                      // audio thread
    std::uint32_t fade_pos_{0};
    std::uint32_t fade_frames_{1};
    std::atomic<int> active_pub_{0};
    std::atomic<std::uint64_t> rejected_switches_{0};
    std::uint64_t illegal_writes_{0};     // control
    std::uint64_t slot_fills_{0};         // control
    Channel left_;
    Channel right_;
};

} // namespace ciayn::dsp
