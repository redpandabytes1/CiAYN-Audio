// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Progress of a long preset operation (M18). Returning false asks to
// cancel; it is honoured only where the operation can still stop without
// changing anything.

#include <cstddef>
#include <functional>

namespace ciayn::presets {

enum class Stage { reading, hashing, verifying, snapshot, staging, applying, cleanup };
[[nodiscard]] const char* to_string(Stage s) noexcept;
using Progress = std::function<bool(Stage stage, std::size_t done, std::size_t total)>;

} // namespace ciayn::presets
