// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ciayn/dsp/audio_block.hpp>
#include <ciayn/dsp/audio_processor.hpp>
#include <ciayn/dsp/live_update.hpp>
#include <ciayn/dsp/param_ramp.hpp>
#include <ciayn/dsp/thread_role.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace ciayn::dsp {

struct ClarityConfig {
    static constexpr double min_intensity = 0.0;
    static constexpr double max_intensity = 1.0;
    static constexpr double min_presence_db = 0.0;
    static constexpr double max_presence_db = 6.0;
    static constexpr double min_detail_db = 0.0;
    static constexpr double max_detail_db = 4.0;
    static constexpr double min_sensitivity = 0.0;
    static constexpr double max_sensitivity = 1.0;
    static constexpr double min_attack_ms = 1.0;
    static constexpr double max_attack_ms = 100.0;
    static constexpr double min_release_ms = 20.0;
    static constexpr double max_release_ms = 1000.0;

    // Supported sample rates (the detail band needs fs >= 22.05 kHz).
    static constexpr std::uint32_t min_sample_rate = 22050;
    static constexpr std::uint32_t max_sample_rate = 384000;

    // Scales both enhancement gains linearly. 0 = exact bypass.
    double intensity{0.0};

    // Maximum boost at the band centre (full intensity, full masking).
    double presence_boost_db{3.0};
    double detail_boost_db{1.5};

    // Lowers the masking threshold: theta = 6 - 18 * sensitivity dB.
    double masking_sensitivity{0.5};

    // Time constants of the control signal: attack when the masking
    // target rises, release when it falls.
    double attack_ms{10.0};
    double release_ms{150.0};
};

enum class ClarityError {
    none,
    sample_rate_invalid,
    intensity_invalid,
    presence_invalid,
    detail_invalid,
    sensitivity_invalid,
    attack_invalid,
    release_invalid,
};

[[nodiscard]]
const char* to_string(ClarityError error) noexcept;

// Sample-rate-independent validation. Reports the first problem found.
[[nodiscard]]
ClarityError validate_config(const ClarityConfig& config) noexcept;

// CiAYN Clarity v1: adaptive spectral clarity enhancer.
//
// Per channel, three band-pass biquads (RBJ, constant 0 dB peak):
//   low-mid 200-1500 Hz (detector only), presence 1.5-5 kHz and
//   detail 5 kHz - min(12 kHz, 0.45 fs).
// A stereo-linked detector compares smoothed low-mid energy with presence
// and detail energy:
//   M_x = 10 log10((E_low + eps) / (E_x + eps))
//   T_x = clamp((M_x - (6 - 18 s)) / 18, 0, 1)
//   c_x follows T_x with attack/release one-pole smoothing.
// Output (same gains on both channels):
//   y = x + G_p BP_p(x) + G_d BP_d(x),  G = intensity * c * (10^(dB/20) - 1).
// Because Re BP >= 0, the effect never attenuates any frequency, and DC
// and Nyquist pass unchanged.
//
// intensity == 0, or both boosts == 0, is an exact bypass.
//
// Threading: set_config(), prepare() and reset() run on a control thread
// while processing is stopped. Diagnostic accessors read audio-thread state
// and are meaningful only while processing is stopped (or on the audio
// thread). There is no live parameter change in v1.
class ClarityEnhancer final : public AudioProcessor {
public:
    static constexpr std::size_t band_count = 3;   // low-mid, presence, detail
    static constexpr std::size_t low_band = 0;
    static constexpr std::size_t presence_band = 1;
    static constexpr std::size_t detail_band = 2;

    static constexpr double low_lo_hz = 200.0;
    static constexpr double low_hi_hz = 1500.0;
    static constexpr double presence_lo_hz = 1500.0;
    static constexpr double presence_hi_hz = 5000.0;
    static constexpr double detail_lo_hz = 5000.0;
    static constexpr double detail_hi_hz = 12000.0;
    static constexpr double max_edge_fraction = 0.45;   // of the sample rate

    // Detector constants.
    static constexpr double energy_time_ms = 10.0;
    static constexpr double energy_floor = 1.0e-10;   // -100 dB
    static constexpr double threshold_base_db = 6.0;
    static constexpr double threshold_slope_db = 18.0;
    static constexpr double span_db = 18.0;

    static constexpr double flush_threshold = 1.0e-30;

    // Normalised band-pass coefficients:
    //   H(z) = b0 (1 - z^-2) / (1 + a1 z^-1 + a2 z^-2).
    struct BandPass {
        double centre_hz{0.0};
        double q{0.0};
        double b0{0.0};
        double a1{0.0};
        double a2{0.0};
    };

    explicit ClarityEnhancer(ClarityConfig config = {}) noexcept;

    // Validates and stores a configuration, applied at the next prepare().
    // On error the stored configuration is unchanged.
    [[nodiscard]]
    ClarityError set_config(const ClarityConfig& config) noexcept;

    [[nodiscard]]
    const ClarityConfig& config() const noexcept { return config_.get(); }

    // ---- derivation helpers (shared by prepare() and live updates) ----
    // intensity * (10^(dB/20) - 1)
    [[nodiscard]] static double boost_max_for(double intensity, double boost_db) noexcept;
    // 6 - 18 * sensitivity
    [[nodiscard]] static double threshold_for(double sensitivity) noexcept;
    // 1 - exp(-1 / (ms/1000 * fs))
    [[nodiscard]] static double time_coef_for(double time_ms, std::uint32_t sample_rate) noexcept;

    // Real-time (audio thread, between blocks):
    //   clarity_boosts: ramps presence/detail maximum gains over 20 ms.
    //     Leaving bypass first clears the (frozen) filter and detector state
    //     - a fixed, small amount of work; entering bypass happens only
    //     after the ramp has reached zero.
    //   clarity_detector: threshold and attack/release coefficients.
    void apply_live(const LiveUpdate& update) noexcept;

    // Audio-thread view (or while stopped).
    [[nodiscard]] double presence_max_target() const noexcept { return presence_ramp_.target(); }
    [[nodiscard]] double detail_max_target() const noexcept { return detail_ramp_.target(); }
    [[nodiscard]] bool ramping() const noexcept
    {
        return presence_ramp_.active() || detail_ramp_.active();
    }

    [[nodiscard]]
    ClarityError last_error() const noexcept { return last_error_; }

    // Clears filter histories, detector energies and controls.
    void reset() noexcept;

    [[nodiscard]]
    std::uint32_t latency_samples() const noexcept { return 0; }

    [[nodiscard]]
    bool is_bypassed() const noexcept { return bypass_; }

    [[nodiscard]]
    const std::array<BandPass, band_count>& bands() const noexcept { return bands_; }

    // Upper edge of the detail band for the prepared rate.
    [[nodiscard]]
    double detail_upper_hz() const noexcept { return detail_upper_hz_; }

    // Masking threshold theta(s) in dB for the prepared configuration.
    [[nodiscard]]
    double threshold_db() const noexcept { return threshold_db_; }

    // Diagnostics (latest frame).
    [[nodiscard]]
    double presence_control() const noexcept { return control_[0]; }
    [[nodiscard]]
    double detail_control() const noexcept { return control_[1]; }
    [[nodiscard]]
    double presence_masking_db() const noexcept { return masking_db_[0]; }
    [[nodiscard]]
    double detail_masking_db() const noexcept { return masking_db_[1]; }
    [[nodiscard]]
    double presence_gain() const noexcept { return presence_max_ * control_[0]; }
    [[nodiscard]]
    double detail_gain() const noexcept { return detail_max_ * control_[1]; }

    // Stage switch hooks (audio thread, see AudioProcessorChain).
    // rearm_rt(): clears the filter and detector state.
    // settle_rt(): while switched off, completes the boost ramps.
    void rearm_rt() noexcept;
    void settle_rt() noexcept;

private:
    bool on_prepare(std::uint32_t sample_rate,
                    std::uint32_t max_frames) override;

    void do_process(const AudioBlock& block) noexcept override;

    template <bool Ramped>
    void run(const AudioBlock& block) noexcept;
    void clear_state() noexcept;

    ControlOwned<ClarityConfig> config_;
    ClarityError last_error_{ClarityError::none};

    // Prepared parameters.
    bool bypass_{true};
    std::array<BandPass, band_count> bands_{};
    double detail_upper_hz_{0.0};
    double threshold_db_{0.0};
    double energy_coef_{0.0};
    double attack_coef_{0.0};
    double release_coef_{0.0};
    double presence_max_{0.0};   // intensity * (10^(dB/20) - 1)
    double detail_max_{0.0};

    // Audio-thread state: [channel][band] TDF-II states, linked detector.
    std::array<std::array<std::array<double, 2>, band_count>, 2> state_{};
    std::array<double, band_count> energy_{};
    std::array<double, 2> control_{};      // presence, detail
    std::array<double, 2> masking_db_{};

    // Live-update state (audio thread).
    ParamRamp presence_ramp_;
    ParamRamp detail_ramp_;
    std::uint32_t boost_ramp_frames_{1};
};

} // namespace ciayn::dsp
