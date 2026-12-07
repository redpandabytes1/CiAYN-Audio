// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Bounded, lock-free, single-producer / single-consumer queue.
//
// - The producer is the control thread; the consumer is the real-time audio
//   thread (or the control thread itself while the audio side is quiescent,
//   see StereoBridge's quiescence protocol).
// - No allocation after construction: storage is an in-object array.
// - try_push / try_pop never block, never spin and never allocate.
// - Ordering: an element written before try_push() returns true is fully
//   visible to the consumer that pops it (release on tail_, acquire on load).
//   The slot is reusable by the producer only after the consumer's release
//   store of head_, which the producer acquires.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace ciayn::control {

inline constexpr std::size_t cache_line_size = 64;

template <typename T, std::size_t Capacity>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "elements are copied by value");
    static_assert(std::atomic<std::size_t>::is_always_lock_free);

public:
    static constexpr std::size_t capacity = Capacity;

    SpscQueue() = default;
    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    // ---- producer ------------------------------------------------------

    [[nodiscard]] bool try_push(const T& value) noexcept
    {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ >= Capacity) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ >= Capacity)
                return false;
        }
        slots_[tail & (Capacity - 1)] = value;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Free slots as seen by the producer (a lower bound: the consumer may
    // have freed more since).
    [[nodiscard]] std::size_t free_slots() noexcept
    {
        head_cache_ = head_.load(std::memory_order_acquire);
        return Capacity - (tail_.load(std::memory_order_relaxed) - head_cache_);
    }

    // ---- consumer ------------------------------------------------------

    [[nodiscard]] bool try_pop(T& out) noexcept
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_)
                return false;
        }
        out = slots_[head & (Capacity - 1)];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Peeks at the front element without removing it (consumer only).
    [[nodiscard]] const T* front() noexcept
    {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_)
                return nullptr;
        }
        return &slots_[head & (Capacity - 1)];
    }

    // Number of queued elements (approximate from either side; exact while
    // the other side is idle).
    [[nodiscard]] std::size_t size() const noexcept
    {
        return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
    }

private:
    alignas(cache_line_size) std::atomic<std::size_t> head_{0};   // written by consumer
    alignas(cache_line_size) std::size_t tail_cache_{0};          // consumer-private
    alignas(cache_line_size) std::atomic<std::size_t> tail_{0};   // written by producer
    alignas(cache_line_size) std::size_t head_cache_{0};          // producer-private
    alignas(cache_line_size) std::array<T, Capacity> slots_{};
};

} // namespace ciayn::control
