// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <span>

namespace ciayn::dsp {

// Decay-time estimate from an impulse response (non-real-time analysis
// utility; allocates; never used by audio processing).
struct Rt60Estimate {
    bool valid{false};

    // Extrapolated time to -60 dB, from the fitted decay slope.
    double t60_seconds{0.0};

    // Coefficient of determination of the linear fit (1 = perfectly linear).
    double r_squared{0.0};

    // Fitted sample range [fit_begin, fit_end).
    std::size_t fit_begin{0};
    std::size_t fit_end{0};
};

// Schroeder method: E[n] = sum_{k >= n} energy[k] (backward integration),
// expressed in dB relative to E[0]. A least-squares line is fitted where
// upper_db >= EDC > lower_db (default -5 .. -35 dB, i.e. T30) and
// extrapolated to 60 dB of decay.
//
// `energy` holds the squared impulse response (for stereo: hL^2 + hR^2).
// The response must be long enough for the EDC to fall below lower_db;
// otherwise the result is invalid.
[[nodiscard]]
Rt60Estimate estimate_rt60(std::span<const double> energy, double sample_rate,
                           double upper_db = -5.0, double lower_db = -35.0);

} // namespace ciayn::dsp
