#pragma once

#include <ciayn/dsp/audio_block.hpp>

namespace ciayn::dsp {

// Common interface for every CiAYN DSP processor.
//
// Real-time contract:
// Implementations must not allocate memory, acquire blocking
// locks, perform file/network I/O, or execute blocking operations
// inside process().
//
// The caller must supply a valid AudioBlock.
class AudioProcessor {
public:
    virtual ~AudioProcessor() = default;

    virtual void process(AudioBlock& block) noexcept = 0;
};

} // namespace ciayn::dsp
