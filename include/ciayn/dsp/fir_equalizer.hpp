#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/fir_design.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ciayn::dsp {

// Stereo linear-phase FIR equalizer (v1).
//
// - Coefficients are designed in prepare() (see fir_design.hpp), never in
//   process(). All processing memory is allocated in prepare().
// - Left and right have independent filter histories, preserved across
//   consecutive blocks.
// - Latency (group delay) is latency_samples() = (taps - 1) / 2 samples
//   at every frequency.
//
// Threading (v1)
// --------------
// set_config(), prepare() and reset() are control-thread operations that
// must only run while processing is stopped. set_config() stores a new
// configuration that takes effect at the next successful prepare();
// until then process() keeps using the active coefficients. There is no
// live coefficient replacement in v1.
class FirEqualizer final : public AudioProcessor {
public:
    explicit FirEqualizer(FirEqualizerConfig config = {});

    // Validates sample-rate-independent constraints. On error the stored
    // configuration is unchanged. Nyquist constraints are checked by
    // prepare(). Processing must be stopped; call prepare() afterwards.
    [[nodiscard]]
    FirEqError set_config(FirEqualizerConfig config);

    // The stored configuration (applied at the next prepare()).
    [[nodiscard]]
    const FirEqualizerConfig& config() const noexcept { return config_; }

    // Result of the most recent set_config() or prepare().
    [[nodiscard]]
    FirEqError last_error() const noexcept { return last_error_; }

    // Clears both channel histories. Processing must be stopped.
    void reset() noexcept;

    // Group delay of the active filter in samples; 0 when unprepared.
    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept;

    // Active coefficients; empty when unprepared.
    [[nodiscard]]
    std::span<const float> coefficients() const noexcept;

    // Requested vs realised response of the active filter (non-real-time).
    [[nodiscard]]
    ResponseReport measure_response(std::size_t num_points = 512) const;

private:
    struct Channel {
        // Doubled circular history: every sample is stored at pos and
        // pos + taps, so the newest `taps` samples are always contiguous
        // at history[pos .. pos + taps).
        std::vector<float> history;
        std::uint32_t pos{0};
    };

    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    float filter_sample(Channel& channel, float input) const noexcept;

    FirEqualizerConfig config_;
    FirEqError last_error_{FirEqError::none};

    // Active state, replaced only by a successful prepare().
    std::vector<float> coefficients_;
    std::vector<EqBand> active_bands_;
    Channel left_;
    Channel right_;
};

} // namespace ciayn::dsp
