// SPDX-License-Identifier: GPL-3.0-or-later
// SpscQueue: FIFO order, wrap-around, full/empty behaviour and a
// two-thread stress run (order + checksum). Run under TSan too.

#include <ciayn/control/spsc_queue.hpp>

#include "test_check.hpp"

#include <cstdint>
#include <thread>

namespace {

using ciayn::control::SpscQueue;
using ciayn::test::check;

struct Item {
    std::uint64_t seq;
    double payload[4];
};

void single_thread()
{
    SpscQueue<Item, 8> q;
    Item out{};
    check(!q.try_pop(out), "empty queue pops nothing");
    check(q.front() == nullptr, "empty queue has no front");

    bool all_pushed = true;
    for (std::uint64_t i = 0; i < 8; ++i)
        all_pushed = all_pushed && q.try_push(Item{i, {double(i), 0, 0, 0}});
    check(all_pushed, "8 items fit a capacity-8 queue");
    check(!q.try_push(Item{99, {}}), "full queue rejects try_push");
    check(q.free_slots() == 0 && q.size() == 8, "full queue: 0 free, size 8");

    bool order = true;
    for (std::uint64_t i = 0; i < 8; ++i)
        order = order && q.try_pop(out) && out.seq == i && out.payload[0] == double(i);
    check(order, "FIFO order preserved");
    check(!q.try_pop(out), "drained queue is empty");

    // Wrap-around many times with varying fill levels.
    std::uint64_t next_in = 0;
    std::uint64_t next_out = 0;
    bool wrap_ok = true;
    for (int round = 0; round < 1000; ++round) {
        const int n = 1 + round % 4;   // at most 4 queued before: never overflows
        for (int k = 0; k < n; ++k)
            wrap_ok = q.try_push(Item{next_in++, {}}) && wrap_ok;
        const int m = 1 + (round * 7) % n;
        for (int k = 0; k < m; ++k)
            wrap_ok = q.try_pop(out) && out.seq == next_out++ && wrap_ok;
        while (q.size() > 4)
            wrap_ok = q.try_pop(out) && out.seq == next_out++ && wrap_ok;
    }
    while (q.try_pop(out))
        wrap_ok = wrap_ok && out.seq == next_out++;
    check(wrap_ok && next_in == next_out, "wrap-around keeps order with varying fill levels");

    const Item* f = nullptr;
    static_cast<void>(q.try_push(Item{7, {}}));
    f = q.front();
    check(f != nullptr && f->seq == 7 && q.size() == 1, "front() peeks without removing");
    static_cast<void>(q.try_pop(out));
}

void two_threads()
{
    constexpr std::uint64_t count = 10'000'000;
    static SpscQueue<Item, 256> q;
    std::uint64_t producer_sum = 0;
    std::uint64_t consumer_sum = 0;
    bool in_order = true;

    std::thread consumer([&] {
        std::uint64_t expect = 0;
        Item it{};
        while (expect < count) {
            if (q.try_pop(it)) {
                if (it.seq != expect || it.payload[1] != double(it.seq % 1000))
                    in_order = false;
                consumer_sum += it.seq * 2654435761ULL;
                ++expect;
            }
        }
    });
    for (std::uint64_t i = 0; i < count;) {
        if (q.try_push(Item{i, {0, double(i % 1000), 0, 0}})) {
            producer_sum += i * 2654435761ULL;
            ++i;
        }
    }
    consumer.join();
    check(in_order, "2 threads x 10^7 items: strict FIFO order, payload intact");
    check(producer_sum == consumer_sum, "2 threads x 10^7 items: checksum matches");
    check(q.size() == 0, "queue empty after the stress run");
}

} // namespace

int main()
{
    single_thread();
    two_threads();
    return ciayn::test::finish("SpscQueue");
}
