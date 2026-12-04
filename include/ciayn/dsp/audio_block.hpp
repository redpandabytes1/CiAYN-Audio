#pragma once

#include <cstdint>

namespace ciayn::dsp {

struct AudioBlock {
    float* left_channel{nullptr};
    float* right_channel{nullptr};

    std::uint32_t frame_count{0};
    std::uint32_t sample_rate{0};

    [[nodiscard]]
    bool is_valid() const noexcept
    {
        return left_channel != nullptr
            && right_channel != nullptr
            && frame_count > 0
            && sample_rate > 0;
    }
};

} // namespace ciayn::dsp
