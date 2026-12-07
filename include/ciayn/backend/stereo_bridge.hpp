// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/control/spsc_queue.hpp>
#include <ciayn/dsp/effect_chain.hpp>
#include <ciayn/dsp/live_update.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace ciayn::backend {

// Processing presets for the backend application.
enum class Preset {
    neutral,   // EffectChain defaults: flat FIR, clarity/surround/reverb off,
               // limiter at -1 dBFS (5 ms lookahead).
    demo,      // moderate non-default settings that activate all five effects.
};

[[nodiscard]]
const char* to_string(Preset preset) noexcept;

// Parses "neutral" or "demo". Returns false for anything else.
[[nodiscard]]
bool parse_preset(const char* text, Preset& preset) noexcept;

// Configures every effect for the preset (control thread, chain stopped).
// Returns false if any configuration is rejected.
[[nodiscard]]
bool apply_preset(dsp::EffectChain& chain, Preset preset);

// Converts a latency in samples to nanoseconds at sample_rate (rounded).
[[nodiscard]]
std::int64_t latency_ns(std::uint32_t samples, std::uint32_t sample_rate) noexcept;

// One port buffer as seen by the bridge.
//   input:  data = first valid sample, frames = number of valid samples
//   output: data = writable memory,    frames = capacity in samples
// data == nullptr means the buffer is unavailable.
struct PortBuffer {
    float* data{nullptr};
    std::uint32_t frames{0};
};

enum class CallbackStatus {
    processed,          // audio went through the EffectChain
    invalid_duration,   // zero / oversized sample count or invalid rate: nothing written
    not_ready,          // chain not prepared (or stopping): silence written
    rate_mismatch,      // graph rate != prepared rate: silence written
};

[[nodiscard]]
const char* to_string(CallbackStatus status) noexcept;

// Result of one main-loop service() step.
enum class ServiceResult {
    idle,                    // nothing to do
    waiting_for_quiescence,  // stop requested; callbacks still in flight: try again later
    prepared,                // chain prepared for the observed rate; processing enabled
    prepare_failed,          // the chain rejected the observed rate; output stays silent
};

[[nodiscard]]
const char* to_string(ServiceResult result) noexcept;

// One queued live update (M15). Commands are pushed in batches of
// batch_size (1..max_batch) consecutive commands with strictly increasing
// seq; the audio thread applies whole batches only.
struct ControlCommand {
    std::uint64_t seq{0};
    std::uint16_t batch_size{1};
    std::uint16_t batch_index{0};
    dsp::LiveUpdate update;
};

inline constexpr std::size_t control_queue_capacity = 256;
inline constexpr std::size_t max_batch = 32;
inline constexpr std::size_t max_commands_per_cycle = 64;

using ControlQueue = control::SpscQueue<ControlCommand, control_queue_capacity>;

// Result of one quiescent reconfiguration step (control thread).
enum class ReconfigureResult {
    waiting,      // callbacks still in flight: call again on the next tick
    deferred,     // never prepared yet (no audio so far): used at the first prepare
    prepared,     // the new configuration is prepared and processing resumed
    restored,     // the new configuration failed; restore() ran and the old one is prepared
    failed,       // both failed: processing stays disabled (silence)
    stopped,      // the bridge is stopped
};

[[nodiscard]]
const char* to_string(ReconfigureResult result) noexcept;

// Lock-free counters, written by the real-time callback (relaxed).
struct BridgeCounters {
    std::atomic<std::uint64_t> callbacks{0};
    std::atomic<std::uint64_t> processed{0};
    std::atomic<std::uint64_t> invalid_duration{0};
    std::atomic<std::uint64_t> not_ready{0};
    std::atomic<std::uint64_t> rate_mismatch{0};
    std::atomic<std::uint64_t> missing_input{0};    // input port without buffer
    std::atomic<std::uint64_t> short_input{0};      // input with fewer valid samples than requested
    std::atomic<std::uint64_t> missing_output{0};   // output port without buffer
    std::atomic<std::uint64_t> small_output{0};     // output buffer smaller than the cycle
    std::atomic<std::uint64_t> chunked{0};          // cycles longer than max_frames
    std::atomic<std::uint64_t> latch_muted{0};      // processed cycles muted by the output latch (M19)
    std::atomic<std::uint64_t> nonfinite{0};        // processed cycles with NaN/Inf output (muted, M19)
    // R4 hold (M20): processed output of the confirming cycles is kept and
    // released, in order, once the latch opens (instead of being lost).
    std::atomic<std::uint64_t> hold_cycles{0};           // confirming cycles whose output was held
    std::atomic<std::uint64_t> hold_releases{0};         // latch openings that released held output
    std::atomic<std::uint64_t> hold_drained_frames{0};   // exact-silence frames skipped to drain the hold
    std::atomic<std::uint64_t> hold_discarded_frames{0}; // held frames dropped (fail-closed: NaN,
                                                         // new generation, output disabled, not ready)
    std::atomic<std::uint64_t> hold_overflow{0};         // a cycle did not fit: legacy mute for it
};

// Snapshot of the output latch (M19), for status reports (main loop).
struct LatchState {
    bool engaged{false};        // the latch is in use (smart mode)
    bool route_capture{false};  // R1, as last reported by set_route()
    bool route_output{false};   // R2, as last reported by set_route()
    bool open{false};           // R4: audio passes
    std::uint32_t generation{0};
    std::uint32_t hold_frames{0};  // processed frames held now = latency added (M20)
};

// Bridges PipeWire-style port buffers to the planar stereo EffectChain.
// Contains no PipeWire code, so it is unit-tested in every build.
//
// Real-time side: process() (one call per graph cycle, never concurrently
// with itself).
// Control side: chain() configuration, service(), stop(), on the main loop.
//
// Quiescence protocol (no locks, no spinning):
//   process():  in_flight.fetch_add(1, seq_cst)
//               if (!ready.load(seq_cst)) -> silence, in_flight.fetch_sub(1, release)
//               ... use the chain ...
//               in_flight.fetch_sub(1, release)
//   service():  ready.store(false, seq_cst)            (request stop)
//               if (in_flight.load(seq_cst) != 0) -> defer to the next timer tick
//               prepare the chain; ready.store(true, release)
//
// Live control (M15)
// ------------------
// The control thread pushes ControlCommand batches into an SPSC queue
// (push_batch, all-or-nothing). A processed callback applies at most
// max_commands_per_cycle commands, whole batches only, before processing,
// then publishes applied_seq_ (release) after the block: the audio thread
// is the ONLY writer of applied_seq_. After a quiescent prepare
// (rate change, reconfigure or compaction) the control thread sets
// prepared_through_seq_ BEFORE ready_.store(true, release); the first
// processed callback, which acquires ready_, raises applied_seq_ to it.
// So applied_seq_ never covers a command before audio was processed with
// it: if the graph is suspended, applied_seq_ simply does not move.
//
// Output latch (M19, smart mode only; engage_output_latch())
// ----------------------------------------------------------
// While engaged, processed audio reaches the outputs only when the latch is
// open; otherwise the outputs receive zeros (the chain still runs, so its
// state stays continuous). The main loop reports the routing with
// set_route(R1 capture linked to the gate monitor, R2 output linked to a
// real sink); the output is enabled only while both hold. The audio thread
// opens the latch after latch_confirm_cycles consecutive processed cycles
// with finite output at the current prepare generation while enabled
// (R4), and closes it on: a new generation (every successful prepare or
// reconfiguration, published before ready_), the output being disabled,
// or any non-finite output sample. The cycles that confirm R4 are muted.
//
// R4 hold (M20), at startup only: until the latch has opened for the first
// time in this engine, the device receives zeros during the confirming
// cycles, as before, but their PROCESSED output (after the chain, after the finite
// check) is kept in a preallocated ring of hold_capacity frames instead of
// being dropped. When R4 opens the latch, the device receives the ring
// followed by the current cycle, in order: no audio received at startup is
// lost, at the cost of up to latch_confirm_cycles quanta of extra latency.
// That delay is drained by skipping exact digital silence (L == R == 0.0) at
// the head of the ring, at most the held amount; non-silent frames are never
// skipped. The ring never receives raw input, and is emptied - never
// released - on any non-finite cycle, a new generation, the output being
// disabled, a not-ready or rate-mismatch cycle, or a cycle that does not fit
// (then that cycle is muted as before). Opening is unchanged: R4 still
// requires latch_confirm_cycles consecutive verified cycles. Later
// re-prepares (reconfigure, preset load, rate change) while audio flows keep
// the plain mute, so the latency in normal operation is never changed. The
// ring and its indices are audio-thread only; no allocation, lock or I/O.
// The latch state is written only by the audio thread (atomics, relaxed /
// release); the main loop only reads it. No allocation, lock or I/O.
//
// All four operations on ready/in_flight in the stop path are sequentially
// consistent, so they have a single total order S. A callback that read
// ready == true performed its fetch_add before that load, and the load
// precedes the store of false in S; the main loop's later load of in_flight
// therefore sees that callback until its fetch_sub (release), which the
// main loop's load (acquire) synchronises with. A callback whose fetch_add
// follows the main loop's load of 0 also has its load of ready after the
// store of false, so it reads false and does not touch the chain. Hence,
// once service() observes in_flight == 0 after storing false, no callback
// is using the chain and none can start using it until ready is set again.
class StereoBridge {
public:
    // Maximum frames per EffectChain block (PipeWire's default hard quantum
    // limit). Longer cycles are processed in consecutive chunks.
    static constexpr std::uint32_t max_frames = 8192;

    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);

    // Allocates the scratch buffers (not real-time).
    StereoBridge();

    StereoBridge(const StereoBridge&) = delete;
    StereoBridge& operator=(const StereoBridge&) = delete;

    // Configuration access. Only while processing is disabled (before the
    // first successful service(), or after stop()).
    [[nodiscard]] dsp::EffectChain& chain() noexcept { return chain_; }
    [[nodiscard]] const dsp::EffectChain& chain() const noexcept { return chain_; }

    // ---- real-time side ------------------------------------------------

    // Processes one graph cycle of `n_samples` at rate rate_num/rate_denom
    // (PipeWire clock.rate, normally 1/48000).
    //
    // - Invalid cycle (n == 0, n > 2^31, rate_num != 1, rate_denom == 0):
    //   nothing is written; returns invalid_duration.
    // - Not ready or rate mismatch: every present output is filled with
    //   zeros over min(n, capacity) samples; the chain does not advance.
    // - Otherwise the chain advances by exactly n frames:
    //   * a missing input is read as zeros; a short input is zero-padded;
    //   * an output that is missing or smaller than n is processed into a
    //     preallocated scratch buffer (and discarded); a too-small output
    //     receives zeros over its capacity, never partial or stale audio;
    //   * cycles longer than max_frames are processed in chunks.
    // No allocation, locking, I/O or logging.
    CallbackStatus process(PortBuffer in_left, PortBuffer in_right,
                           PortBuffer out_left, PortBuffer out_right,
                           std::uint64_t n_samples, std::uint32_t rate_num,
                           std::uint32_t rate_denom) noexcept;

    // ---- control side (main loop) --------------------------------------

    // One step of the reconfiguration state machine (call from a timer).
    // Prepares the chain for the most recently observed graph rate when it
    // differs from the prepared rate. Never blocks and never spins.
    [[nodiscard]]
    ServiceResult service();

    // Permanently disables processing (shutdown): callbacks output silence
    // from the next cycle and service() no longer re-enables the chain.
    // Returns true when no callback is in flight. Call again until true
    // (or destroy the PipeWire filter first) before tearing down.
    bool stop() noexcept;

    [[nodiscard]] bool is_stopped() const noexcept { return stopped_; }

    [[nodiscard]] bool is_ready() const noexcept { return ready_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint32_t in_flight() const noexcept { return in_flight_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint32_t observed_rate() const noexcept { return observed_rate_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint32_t max_observed_frames() const noexcept { return max_observed_frames_.load(std::memory_order_relaxed); }

    // ---- live control: control side (main loop) -------------------------

    // Pushes a whole batch (n <= max_batch) or nothing. Never blocks.
    [[nodiscard]] bool push_batch(const ControlCommand* commands, std::size_t n) noexcept;

    // Records that every command/request with seq <= `seq` has been
    // accepted into the desired configuration (covered by the next prepare).
    void note_accepted(std::uint64_t seq) noexcept
    {
        if (seq > accepted_seq_)
            accepted_seq_ = seq;
    }
    [[nodiscard]] std::uint64_t accepted_seq() const noexcept { return accepted_seq_; }

    // Highest seq confirmed by the audio thread (acquire).
    [[nodiscard]] std::uint64_t applied_seq() const noexcept
    {
        return applied_seq_.load(std::memory_order_acquire);
    }

    // Marker of the most recent quiescent prepare/compaction (main loop).
    [[nodiscard]] std::uint64_t prepared_through_seq() const noexcept { return prepared_through_seq_; }

    [[nodiscard]] std::size_t queued() const noexcept { return queue_.size(); }
    [[nodiscard]] std::size_t queue_free() noexcept { return queue_.free_slots(); }

    // Quiescent re-prepare at the current rate with the chain's (already
    // updated) configuration. On failure calls restore() (which must put
    // the previous configuration back) and prepares again. Queued commands
    // are discarded: their values are already in the configuration.
    [[nodiscard]] ReconfigureResult reconfigure(const std::function<void()>& restore);

    // Suspended graph only: applies every queued command on the control
    // thread under quiescence and marks them for acknowledgement by the
    // next processed callback. Returns false if a callback is in flight or
    // the bridge is not ready.
    [[nodiscard]] bool compact() noexcept;

    // Test hook: the next `n` chain prepares fail as if a stage rejected
    // its configuration.
    void inject_prepare_failures(int n) noexcept { injected_failures_ = n; }

    // Test hook: simulates a callback in flight (as process() does between
    // its fetch_add and fetch_sub), so quiescence waits deterministically.
    void test_hold_callback(bool hold) noexcept
    {
        if (hold)
            in_flight_.fetch_add(1, std::memory_order_seq_cst);
        else
            in_flight_.fetch_sub(1, std::memory_order_release);
    }

    [[nodiscard]] bool reconfigure_pending() const noexcept { return reconfigure_pending_; }

    // Valid after a successful service() (main loop only).
    [[nodiscard]] std::uint32_t prepared_rate() const noexcept { return prepared_rate_; }
    [[nodiscard]] std::uint32_t failed_rate() const noexcept { return failed_rate_; }
    [[nodiscard]] std::uint32_t latency_samples() const noexcept { return chain_.latency_samples(); }

    [[nodiscard]] const BridgeCounters& counters() const noexcept { return counters_; }

    // ---- output latch (M19) -------------------------------------------------

    static constexpr std::uint32_t latch_confirm_cycles = 2;
    static constexpr std::uint32_t hold_capacity = (latch_confirm_cycles + 1) * max_frames;

    // Engages the latch (before audio starts; it cannot be disengaged).
    void engage_output_latch() noexcept { latch_engaged_.store(true, std::memory_order_release); }

    // Main loop: R1 (capture linked to the gate monitor) and R2 (output
    // linked to a real sink). The output is enabled only while both hold.
    void set_route(bool capture_linked, bool output_linked) noexcept
    {
        route_capture_.store(capture_linked, std::memory_order_relaxed);
        route_output_.store(output_linked, std::memory_order_relaxed);
        output_enabled_.store(capture_linked && output_linked, std::memory_order_release);
    }

    [[nodiscard]] LatchState latch_state() const noexcept
    {
        return {latch_engaged_.load(std::memory_order_acquire), route_capture_.load(std::memory_order_relaxed),
                route_output_.load(std::memory_order_relaxed), latch_open_.load(std::memory_order_acquire),
                generation_.load(std::memory_order_relaxed), hold_frames_.load(std::memory_order_relaxed)};
    }

    // Main loop: the rate the streams negotiated (SPA_PARAM_Format), so the
    // chain can be prepared before the first callback (M20). The audio
    // thread keeps reporting the rate it actually runs at.
    void note_negotiated_rate(std::uint32_t rate) noexcept
    {
        if (rate != 0)
            observed_rate_.store(rate, std::memory_order_relaxed);
    }

    // R3: prepared at the rate the graph runs at.
    [[nodiscard]] bool prepared_for_graph() const noexcept
    {
        return is_ready() && prepared_rate_ != 0 && prepared_rate_ == observed_rate();
    }

    // Test hook: the next `n` processed cycles produce a NaN output sample
    // (exercises the non-finite path; wired to CIAYN_TEST_FAULT only in
    // CIAYN_TEST_HOOKS builds of the engine).
    void inject_nonfinite_output(std::uint32_t n) noexcept { injected_nonfinite_.store(n, std::memory_order_relaxed); }

    // RAII marker of an in-flight callback. Used by process(); public so
    // tests can deterministically simulate a callback that is running.
    class CallbackScope {
    public:
        explicit CallbackScope(StereoBridge& bridge) noexcept : bridge_(bridge)
        {
            bridge_.in_flight_.fetch_add(1, std::memory_order_seq_cst);
        }
        ~CallbackScope() { bridge_.in_flight_.fetch_sub(1, std::memory_order_release); }
        CallbackScope(const CallbackScope&) = delete;
        CallbackScope& operator=(const CallbackScope&) = delete;

        // True if the chain may be used for this callback.
        [[nodiscard]] bool ready() const noexcept
        {
            return bridge_.ready_.load(std::memory_order_seq_cst);
        }

    private:
        StereoBridge& bridge_;
    };

private:
    void process_frames(PortBuffer in_left, PortBuffer in_right,
                        PortBuffer out_left, PortBuffer out_right,
                        std::uint32_t n, std::uint32_t rate) noexcept;

    // Applies queued commands (audio thread); returns the last seq or 0.
    std::uint64_t drain_commands() noexcept;
    // Control thread, quiescent: pops everything; returns the last seq.
    std::uint64_t discard_commands() noexcept;
    bool prepare_chain(std::uint32_t rate);
    // Audio thread, after a processed cycle: applies the output latch.
    void apply_latch(PortBuffer out_left, PortBuffer out_right, std::uint32_t n) noexcept;
    // Audio thread: the R4 hold ring (M20).
    void hold_clear() noexcept;
    bool hold_push(const float* left, const float* right, std::uint32_t n) noexcept;
    void hold_emit(float* left, float* right, std::uint32_t n, std::uint32_t drop_budget) noexcept;
    // Main loop: a new prepare generation (before ready_ is set).
    void next_generation() noexcept { generation_.fetch_add(1, std::memory_order_release); }

    dsp::EffectChain chain_;
    std::vector<float> scratch_left_;
    std::vector<float> scratch_right_;

    std::atomic<bool> ready_{false};
    std::atomic<std::uint32_t> in_flight_{0};
    std::atomic<std::uint32_t> observed_rate_{0};
    std::atomic<std::uint32_t> max_observed_frames_{0};

    ControlQueue queue_;
    std::atomic<std::uint64_t> applied_seq_{0};   // written only by the audio thread
    std::uint64_t accepted_seq_{0};               // control thread
    int injected_failures_{0};                    // control thread (tests)
    bool reconfigure_pending_{false};             // main loop: reconfigure() waits for quiescence

    // Main-loop state; read by the callback only after acquiring ready_.
    std::uint64_t prepared_through_seq_{0};
    std::uint32_t prepared_rate_{0};
    std::uint32_t failed_rate_{0};
    bool stopped_{false};

    BridgeCounters counters_;

    // Output latch (M19).
    std::atomic<bool> latch_engaged_{false};
    std::atomic<bool> output_enabled_{false};       // main loop: R1 && R2
    std::atomic<bool> route_capture_{false};
    std::atomic<bool> route_output_{false};
    std::atomic<std::uint32_t> generation_{0};      // main loop: bumped by every prepare
    std::atomic<bool> latch_open_{false};           // audio thread only
    std::atomic<std::uint32_t> injected_nonfinite_{0};
    std::uint32_t latch_generation_{0};             // audio thread only
    std::uint32_t latch_confirmed_{0};              // audio thread only
    // R4 hold ring (M20), preallocated in the constructor; audio thread only.
    std::vector<float> hold_left_;
    std::vector<float> hold_right_;
    std::uint32_t hold_head_{0};
    std::uint32_t hold_count_{0};
    bool hold_blocked_{false};                      // overflowed: no hold until the next reset
    bool latch_ever_opened_{false};                 // the hold applies only before the first opening
    std::atomic<std::uint32_t> hold_frames_{0};     // gauge for status
};

} // namespace ciayn::backend
