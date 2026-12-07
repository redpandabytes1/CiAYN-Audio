// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// RT-context guard for tests (include in exactly ONE translation unit of a
// test executable).
//
// Replaces the global operator new/delete and interposes
// pthread_mutex_lock / pthread_cond_wait / pthread_cond_timedwait. Every
// call made while ciayn::dsp::rt_context() is true (inside an RtScope, i.e.
// on the simulated or real audio path) is counted. Tests assert the counts
// stay 0. Disabled under sanitizers (they intercept the same functions);
// rt_guard_active() reports whether counting is live.

#include <ciayn/dsp/thread_role.hpp>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CIAYN_RT_GUARD_ENABLED 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define CIAYN_RT_GUARD_ENABLED 0
#endif
#endif
#ifndef CIAYN_RT_GUARD_ENABLED
#define CIAYN_RT_GUARD_ENABLED 1
#endif

namespace ciayn::test {

inline std::atomic<std::uint64_t> rt_allocations{0};
inline std::atomic<std::uint64_t> rt_deallocations{0};
inline std::atomic<std::uint64_t> rt_lock_calls{0};

inline constexpr bool rt_guard_active() noexcept { return CIAYN_RT_GUARD_ENABLED != 0; }

inline std::uint64_t rt_violations() noexcept
{
    return rt_allocations.load() + rt_deallocations.load() + rt_lock_calls.load();
}

} // namespace ciayn::test

#if CIAYN_RT_GUARD_ENABLED

#include <dlfcn.h>
#include <pthread.h>

namespace ciayn::test::detail {
inline void note_alloc() noexcept
{
    if (::ciayn::dsp::rt_context())
        rt_allocations.fetch_add(1, std::memory_order_relaxed);
}
inline void note_free(void* p) noexcept
{
    if (p != nullptr && ::ciayn::dsp::rt_context())
        rt_deallocations.fetch_add(1, std::memory_order_relaxed);
}
} // namespace ciayn::test::detail

[[gnu::noinline]] void* operator new(std::size_t n)
{
    ciayn::test::detail::note_alloc();
    if (void* p = std::malloc(n == 0 ? 1 : n))
        return p;
    throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new[](std::size_t n)
{
    ciayn::test::detail::note_alloc();
    if (void* p = std::malloc(n == 0 ? 1 : n))
        return p;
    throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new(std::size_t n, const std::nothrow_t&) noexcept
{
    ciayn::test::detail::note_alloc();
    return std::malloc(n == 0 ? 1 : n);
}
[[gnu::noinline]] void* operator new[](std::size_t n, const std::nothrow_t&) noexcept
{
    ciayn::test::detail::note_alloc();
    return std::malloc(n == 0 ? 1 : n);
}
[[gnu::noinline]] void* operator new(std::size_t n, std::align_val_t a)
{
    ciayn::test::detail::note_alloc();
    const auto al = static_cast<std::size_t>(a);
    if (void* p = std::aligned_alloc(al, (n + al - 1) / al * al))
        return p;
    throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new[](std::size_t n, std::align_val_t a)
{
    return ::operator new(n, a);
}
[[gnu::noinline]] void operator delete(void* p) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete[](void* p) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::size_t) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::align_val_t) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::align_val_t) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t, std::align_val_t) noexcept { ciayn::test::detail::note_free(p); std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { ciayn::test::detail::note_free(p); std::free(p); }

extern "C" {

int pthread_mutex_lock(pthread_mutex_t* m)
{
    using Fn = int (*)(pthread_mutex_t*);
    static Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "pthread_mutex_lock"));
    if (::ciayn::dsp::rt_context())
        ciayn::test::rt_lock_calls.fetch_add(1, std::memory_order_relaxed);
    return real(m);
}

int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m)
{
    using Fn = int (*)(pthread_cond_t*, pthread_mutex_t*);
    static Fn real = reinterpret_cast<Fn>(::dlvsym(RTLD_NEXT, "pthread_cond_wait", "GLIBC_2.3.2"));
    if (::ciayn::dsp::rt_context())
        ciayn::test::rt_lock_calls.fetch_add(1, std::memory_order_relaxed);
    return real(c, m);
}

int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* t)
{
    using Fn = int (*)(pthread_cond_t*, pthread_mutex_t*, const struct timespec*);
    static Fn real =
        reinterpret_cast<Fn>(::dlvsym(RTLD_NEXT, "pthread_cond_timedwait", "GLIBC_2.3.2"));
    if (::ciayn::dsp::rt_context())
        ciayn::test::rt_lock_calls.fetch_add(1, std::memory_order_relaxed);
    return real(c, m, t);
}

} // extern "C"

#endif
