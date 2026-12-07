// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// SHA-256 (FIPS 180-4) and strict base64 (RFC 4648, standard alphabet,
// padded) for preset backups (M18). No dependencies; not cryptographic
// authenticity, only integrity of the bytes.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ciayn::presets {

class Sha256 {
public:
    Sha256() noexcept { reset(); }
    void reset() noexcept;
    void update(const void* data, std::size_t size) noexcept;
    void update(std::string_view s) noexcept { update(s.data(), s.size()); }
    [[nodiscard]] std::array<std::uint8_t, 32> finish() noexcept;   // resets afterwards

private:
    void block(const std::uint8_t* p) noexcept;

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buf_{};
    std::size_t used_{0};
    std::uint64_t total_{0};
};

// Lowercase hex digest of `data`.
[[nodiscard]] std::string sha256_hex(std::string_view data);
[[nodiscard]] bool valid_sha256_hex(std::string_view s) noexcept;

[[nodiscard]] std::string base64_encode(std::string_view bytes);
// Strict: standard alphabet, '=' padding exactly as required, no
// whitespace, no trailing data, canonical (unused bits zero). nullopt if
// invalid.
[[nodiscard]] std::optional<std::string> base64_decode(std::string_view text);

} // namespace ciayn::presets
