// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tickets: the lifecycle record of every accepted change request (§4).
//
//   accepted -> pending -+-> applied     every value it wrote took effect
//                        +-> superseded  a value was replaced by a later
//                        |               request before it took effect
//                        +-> rejected    reconfigure_failed | design_failed
//                        |               (its changes were rolled back)
//                        +-> cancelled   shutting_down | engine_not_ready |
//                                        engine_failed
// A terminal state never changes. The store keeps the most recent 1024
// tickets; older ids are reported as "expired" (they were terminal long
// ago: only terminal tickets are ever evicted).

#include <ciayn/control/event_loop.hpp>
#include <ciayn/control/parameters.hpp>

#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace ciayn::control {

enum class TicketState { pending, applied, superseded, rejected, cancelled };

[[nodiscard]] const char* to_string(TicketState s) noexcept;

enum class TicketKind { live, eq, reconfigure, preset };

struct Ticket {
    std::uint64_t id{0};
    TicketKind kind{TicketKind::live};
    std::uint64_t accept_seq{0};     // acceptance order; covered by a prepare with P >= accept_seq
    std::uint64_t confirm_seq{0};    // queued seq confirming it in a normal step (0: none yet)
    std::vector<std::pair<ParamId, ParamValue>> writes;
    std::string preset;              // load_preset / load_config: the preset name
    std::string preset_source;       // "factory" | "custom" (M17; empty: not a preset)
    std::string preset_id;           // custom preset id
    TicketState state{TicketState::pending};

    // superseded
    std::vector<std::uint64_t> superseded_by;
    std::vector<ParamId> params_superseded;
    std::vector<ParamId> params_applied;
    // rejected
    std::string error_code;
    std::string error_message;
    // cancelled
    std::string reason;
    bool values_remain_configured{false};
    // applied
    std::uint32_t latency_samples{0};
    // EQ: the FIR slot and generation it was published with (-1: never
    // published; e.g. covered by a prepare or superseded before publication)
    int eq_slot{-1};
    std::uint32_t eq_generation{0};

    Clock::time_point created;
    Clock::time_point resolved;

    [[nodiscard]] bool terminal() const noexcept { return state != TicketState::pending; }
};

class TicketStore {
public:
    static constexpr std::size_t capacity = 1024;

    Ticket& create(TicketKind kind)
    {
        Ticket t;
        t.id = next_id_++;
        t.kind = kind;
        t.created = Clock::now();
        tickets_.push_back(std::move(t));
        evict();
        return tickets_.back();
    }

    // nullptr if unknown; *expired is set if the id was evicted.
    [[nodiscard]] Ticket* find(std::uint64_t id, bool* expired = nullptr)
    {
        if (expired != nullptr)
            *expired = false;
        for (auto& t : tickets_)
            if (t.id == id)
                return &t;
        if (expired != nullptr)
            *expired = id != 0 && id < next_id_;
        return nullptr;
    }

    template <typename Fn>
    void for_each_open(Fn&& fn)
    {
        for (auto& t : tickets_)
            if (!t.terminal())
                fn(t);
    }

    [[nodiscard]] std::size_t open_count() const
    {
        std::size_t n = 0;
        for (const auto& t : tickets_)
            n += t.terminal() ? 0U : 1U;
        return n;
    }

    [[nodiscard]] std::uint64_t issued() const noexcept { return next_id_ - 1; }

private:
    void evict()
    {
        while (tickets_.size() > capacity) {
            // Evict the oldest TERMINAL ticket; open tickets are never lost.
            bool evicted = false;
            for (auto it = tickets_.begin(); it != tickets_.end(); ++it) {
                if (it->terminal()) {
                    tickets_.erase(it);
                    evicted = true;
                    break;
                }
            }
            if (!evicted)
                break;
        }
    }

    std::deque<Ticket> tickets_;
    std::uint64_t next_id_{1};
};

} // namespace ciayn::control
