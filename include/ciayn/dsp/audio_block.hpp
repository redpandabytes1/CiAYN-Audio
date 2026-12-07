// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace ciayn::dsp {

// Non-owning view of one block of planar stereo float32 audio.
//
// AudioBlock never allocates and never manages the lifetime of the
// sample arrays it points to. The owner (normally the audio backend
// adapter) must keep both arrays alive for as long as the block is used.
//
// Memory requirements:
// - left_channel and right_channel each point to at least frame_count
//   contiguous float samples.
// - The two channel regions must not overlap. Processors may read and
//   write both channels in place, so overlapping regions would process
//   the same samples twice. is_valid() rejects identical start pointers;
//   partial overlap cannot be detected portably and is the caller's
//   responsibility.
struct AudioBlock {
    float* left_channel{nullptr};
    float* right_channel{nullptr};

    // Number of samples per channel.
    std::uint32_t frame_count{0};

    // Samples per second.
    std::uint32_t sample_rate{0};

    // Structural validation of the block's metadata and pointers.
    // Called once by the caller/backend before processing, never by
    // DSP implementations inside the real-time path.
    [[nodiscard]]
    constexpr bool is_valid() const noexcept
    {
        return left_channel != nullptr
            && right_channel != nullptr
            && left_channel != right_channel
            && frame_count > 0
            && sample_rate > 0;
    }
};

} // namespace ciayn::dsp
