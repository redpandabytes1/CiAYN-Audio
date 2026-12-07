// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The CiAYN gate (Milestone 19): `ciayn-audio --gate ensure|remove|status`
// and the ensure step of `ciayn-audio --smart`. See gate_model.hpp.

#include "gate_model.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ciayn::app::gate {

struct EnsureResult {
    bool ok{false};
    std::uint32_t id{0};
    std::uint64_t serial{0};
    std::string instance;
    bool created{false};
    std::vector<std::uint32_t> destroyed;
    std::string error;
    int attempts{0};   // connection attempts (> 1: PipeWire was not ready yet)
};

// Under the gate lock: reuse the oldest valid gate, remove duplicates and
// stale gates, create one when needed, and verify the result. Requires
// pw_init(). Connects to the PipeWire server of the environment; while that
// server is not ready yet (no socket, nobody listening, gone before any
// change) the connection is retried with a bounded backoff (about 10 s, see
// gate_model.hpp). Every other failure is returned at once.
EnsureResult ensure(const std::optional<std::string>& smart_target);

// `ciayn-audio --gate CMD`: prints one JSON object on stdout and returns the
// exit status (0 ok, 1 PipeWire unavailable / failed, 2 bad command).
int run_gate_command(const std::string& command, const std::optional<std::string>& smart_target);

// Lock file serialising every gate change ($XDG_RUNTIME_DIR/ciayn-audio-gate.lock).
std::string lock_path();

} // namespace ciayn::app::gate
