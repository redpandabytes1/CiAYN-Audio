// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Flush subnormal (denormal) floats to zero for the duration of a scope.
//
// On x86 every arithmetic operation that reads or produces a subnormal float
// takes a microcode slow path (tens to hundreds of times slower). The tail of
// a fade-out reaches the subnormal range; held in the 8191-tap FIR history it
// made one 21 ms audio cycle take ~90 ms, so the real-time thread never slept
// and the kernel's RLIMIT_RTTIME (200 ms) killed the engine (2026-12-11).
//
// DenormalGuard sets flush-to-zero (results) and denormals-are-zero (inputs)
// on construction and restores the previous mode on destruction, so code
// outside the scope (the caller, PipeWire) is unaffected. It changes only
// values whose magnitude is below 1.18e-38 (-758 dBFS): they become 0.
// Real-time safe: two register accesses, no allocation, no system call.

#include <cstdint>

#if defined(__SSE__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace ciayn::dsp {

class DenormalGuard {
public:
#if defined(__SSE__) || defined(__x86_64__)
    using Mode = unsigned int;                       // MXCSR
    static constexpr Mode flush_bits = 0x8040U;      // FTZ (bit 15) | DAZ (bit 6)
    static constexpr Mode status_bits = 0x003FU;     // sticky exception flags, not the mode
    static Mode current_mode() noexcept { return _mm_getcsr(); }
    static void set_mode(Mode m) noexcept { _mm_setcsr(m); }
#elif defined(__aarch64__)
    using Mode = std::uint64_t;                      // FPCR
    static constexpr Mode flush_bits = Mode{1} << 24;   // FZ
    static constexpr Mode status_bits = 0;           // flags live in FPSR
    static Mode current_mode() noexcept
    {
        Mode m;
        asm volatile("mrs %0, fpcr" : "=r"(m));
        return m;
    }
    static void set_mode(Mode m) noexcept { asm volatile("msr fpcr, %0" : : "r"(m)); }
#else
    using Mode = unsigned int;                       // no control: a no-op
    static constexpr Mode flush_bits = 0U;
    static constexpr Mode status_bits = 0U;
    static Mode current_mode() noexcept { return 0U; }
    static void set_mode(Mode) noexcept {}
#endif

    // The mode (control bits) without the sticky status flags.
    static Mode control(Mode m) noexcept { return m & ~status_bits; }

    static bool flushing(Mode m) noexcept { return flush_bits != 0 && (m & flush_bits) == flush_bits; }

    DenormalGuard() noexcept : saved_(current_mode())
    {
        if (!flushing(saved_))
            set_mode(saved_ | flush_bits);
    }
    ~DenormalGuard()
    {
        if (!flushing(saved_))
            set_mode(saved_);
    }
    DenormalGuard(const DenormalGuard&) = delete;
    DenormalGuard& operator=(const DenormalGuard&) = delete;

private:
    Mode saved_;
};

} // namespace ciayn::dsp
