// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Minimal I/O registration interface so the control server runs on any
// single-threaded event loop: PipeWire's main loop (pw_loop_add_io) in
// ciayn-audio, or PollLoop (poll(2)) in the simulator and tests.
// All callbacks run on the loop's thread (the control thread).

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ciayn::control {

inline constexpr std::uint32_t io_in = 1U;
inline constexpr std::uint32_t io_out = 2U;
inline constexpr std::uint32_t io_err = 4U;   // error or hang-up

class EventLoop {
public:
    using IoCallback = std::function<void(std::uint32_t events)>;
    struct Source;

    virtual ~EventLoop() = default;
    virtual Source* add_io(int fd, std::uint32_t mask, IoCallback cb) = 0;
    virtual void update_io(Source* source, std::uint32_t mask) = 0;
    virtual void remove_io(Source* source) = 0;
};

using Clock = std::chrono::steady_clock;

// poll(2)-based loop (simulator, tests).
class PollLoop final : public EventLoop {
public:
    Source* add_io(int fd, std::uint32_t mask, IoCallback cb) override;
    void update_io(Source* source, std::uint32_t mask) override;
    void remove_io(Source* source) override;

    // Waits up to timeout_ms (-1: forever) and dispatches ready sources.
    // Returns false on a poll error other than EINTR.
    bool run_once(int timeout_ms);

private:
    std::vector<std::unique_ptr<Source>> sources_;
    bool dirty_{false};
};

struct EventLoop::Source {
    int fd{-1};
    std::uint32_t mask{0};
    IoCallback cb;
    bool removed{false};
};

} // namespace ciayn::control
