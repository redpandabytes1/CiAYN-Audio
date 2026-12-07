// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// FIR design worker (M15, §5).
//
// One std::thread that designs equalizer coefficients into PRIVATE memory
// (its own std::vector) and hands the result to the control thread. It
// never touches engine objects, so it takes no part in the slot-ownership
// proof. Synchronisation with the control thread uses a mutex and a
// condition variable: neither thread is real-time.
//
// At most one job is in flight. The control thread coalesces requests and
// submits only when idle() is true. Any exception during a design
// (std::bad_alloc, ...) is caught in the worker and returned as a failed
// result; the worker keeps running.

#include <ciayn/dsp/fir_design.hpp>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ciayn::control {

class EqDesigner {
public:
    struct Job {
        std::uint64_t job_id{0};
        std::uint64_t epoch{0};
        dsp::FirEqualizerConfig config;
        std::uint32_t sample_rate{0};
        std::uint32_t expected_taps{0};
    };

    struct Result {
        std::uint64_t job_id{0};
        std::uint64_t epoch{0};
        bool ok{false};
        std::vector<float> coefficients;
        std::string error;
        double design_ms{0.0};
    };

    // Test hooks (applied to the next job).
    enum class Injection { none, fail, throw_bad_alloc, wrong_length, slow };

    EqDesigner() = default;
    ~EqDesigner() { stop(); }
    EqDesigner(const EqDesigner&) = delete;
    EqDesigner& operator=(const EqDesigner&) = delete;

    // Starts the worker. False if the thread cannot be created (or a start
    // failure is injected): live EQ control is then unavailable.
    [[nodiscard]] bool start(bool inject_start_failure = false);
    [[nodiscard]] bool running() const noexcept { return thread_.joinable(); }

    // True if no job is queued or running and no result is waiting.
    [[nodiscard]] bool idle();

    // Submits a job (precondition: idle()). Returns false if not running.
    [[nodiscard]] bool submit(Job job);

    // Takes a finished result, if any.
    [[nodiscard]] std::optional<Result> poll();

    void inject(Injection injection);

    // Stops the worker: waits for the job in progress (it cannot be
    // interrupted) and joins. Any result is discarded.
    void stop();

private:
    void run();

    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<Job> job_;
    std::optional<Result> result_;
    bool busy_{false};
    bool stop_{false};
    Injection injection_{Injection::none};
};

} // namespace ciayn::control
