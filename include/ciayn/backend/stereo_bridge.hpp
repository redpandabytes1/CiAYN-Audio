#pragma once

#include <ciayn/dsp/effect_chain.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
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

    // Valid after a successful service() (main loop only).
    [[nodiscard]] std::uint32_t prepared_rate() const noexcept { return prepared_rate_; }
    [[nodiscard]] std::uint32_t failed_rate() const noexcept { return failed_rate_; }
    [[nodiscard]] std::uint32_t latency_samples() const noexcept { return chain_.latency_samples(); }

    [[nodiscard]] const BridgeCounters& counters() const noexcept { return counters_; }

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

    dsp::EffectChain chain_;
    std::vector<float> scratch_left_;
    std::vector<float> scratch_right_;

    std::atomic<bool> ready_{false};
    std::atomic<std::uint32_t> in_flight_{0};
    std::atomic<std::uint32_t> observed_rate_{0};
    std::atomic<std::uint32_t> max_observed_frames_{0};

    // Main-loop state; read by the callback only after acquiring ready_.
    std::uint32_t prepared_rate_{0};
    std::uint32_t failed_rate_{0};
    bool stopped_{false};

    BridgeCounters counters_;
};

} // namespace ciayn::backend
