// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Thread-role guard for the configuration-ownership contract (M15).
//
// Contract:
//   * The control thread (the single PipeWire main loop) owns every
//     effect configuration (set_config/config), prepare(), reset() and the
//     control-owned FIR slot transitions. Access is serialised because
//     there is exactly one control thread.
//   * The audio thread owns the prepared runtime state. It reaches it only
//     through process() and apply_live() and never reads a configuration.
//
// Mechanical check: StereoBridge::process (and test harnesses) mark the
// audio thread with RtScope. Every control-only entry point asserts
// !rt_context(). With NDEBUG the checks compile to nothing.

#include <cassert>
#include <utility>

namespace ciayn::dsp {

namespace detail {
inline thread_local bool rt_context_flag = false;
} // namespace detail

// True while the calling thread is inside an RtScope (audio processing).
[[nodiscard]] inline bool rt_context() noexcept
{
    return detail::rt_context_flag;
}

// Marks the current thread as running the real-time audio callback.
class RtScope {
public:
    RtScope() noexcept : previous_(detail::rt_context_flag) { detail::rt_context_flag = true; }
    ~RtScope() { detail::rt_context_flag = previous_; }
    RtScope(const RtScope&) = delete;
    RtScope& operator=(const RtScope&) = delete;

private:
    bool previous_;
};

// Temporarily lifts the RT marking (used only by the control thread when it
// is the sole owner of the chain under quiescence; never in a callback).
class ControlScope {
public:
    ControlScope() noexcept : previous_(detail::rt_context_flag) { detail::rt_context_flag = false; }
    ~ControlScope() { detail::rt_context_flag = previous_; }
    ControlScope(const ControlScope&) = delete;
    ControlScope& operator=(const ControlScope&) = delete;

private:
    bool previous_;
};

#define CIAYN_ASSERT_CONTROL_THREAD() \
    assert(!::ciayn::dsp::rt_context() && "control-thread-only operation reached from the audio thread")

// A configuration value owned by the control thread. Every access asserts
// that it does not happen on the audio thread.
template <typename T>
class ControlOwned {
public:
    ControlOwned() = default;
    explicit ControlOwned(T value) : value_(std::move(value)) {}

    [[nodiscard]] const T& get() const noexcept
    {
        CIAYN_ASSERT_CONTROL_THREAD();
        return value_;
    }
    [[nodiscard]] T& get_mut() noexcept
    {
        CIAYN_ASSERT_CONTROL_THREAD();
        return value_;
    }
    void set(T value)
    {
        CIAYN_ASSERT_CONTROL_THREAD();
        value_ = std::move(value);
    }

private:
    T value_{};
};

} // namespace ciayn::dsp
