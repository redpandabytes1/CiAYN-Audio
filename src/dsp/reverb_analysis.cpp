// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/dsp/reverb_analysis.hpp>

#include <cmath>
#include <limits>
#include <vector>

namespace ciayn::dsp {

Rt60Estimate estimate_rt60(std::span<const double> energy, double sample_rate,
                           double upper_db, double lower_db)
{
    Rt60Estimate result;
    if (energy.size() < 3U || !(sample_rate > 0.0) || !(upper_db > lower_db))
        return result;

    // Backward integration (long double accumulator for long responses).
    std::vector<double> edc(energy.size());
    long double sum = 0.0L;
    for (std::size_t i = energy.size(); i-- > 0;) {
        sum += static_cast<long double>(energy[i]);
        edc[i] = static_cast<double>(sum);
    }
    const double total = edc[0];
    if (!(total > 0.0) || !std::isfinite(total))
        return result;

    std::size_t begin = energy.size();
    std::size_t end = energy.size();
    for (std::size_t i = 0; i < edc.size(); ++i) {
        const double db = edc[i] > 0.0 ? 10.0 * std::log10(edc[i] / total)
                                       : -std::numeric_limits<double>::infinity();
        if (begin == energy.size() && db <= upper_db)
            begin = i;
        if (db <= lower_db) {
            end = i;
            break;
        }
    }
    if (begin >= end || end == energy.size() || end - begin < 2U)
        return result;

    // Least-squares fit of EDC(dB) = intercept + slope * n over [begin, end).
    const auto count = static_cast<double>(end - begin);
    double sx = 0.0, sy = 0.0;
    for (std::size_t i = begin; i < end; ++i) {
        sx += static_cast<double>(i);
        sy += 10.0 * std::log10(edc[i] / total);
    }
    const double mx = sx / count;
    const double my = sy / count;
    double sxx = 0.0, sxy = 0.0, syy = 0.0;
    for (std::size_t i = begin; i < end; ++i) {
        const double dx = static_cast<double>(i) - mx;
        const double dy = 10.0 * std::log10(edc[i] / total) - my;
        sxx += dx * dx;
        sxy += dx * dy;
        syy += dy * dy;
    }
    if (!(sxx > 0.0) || !(syy > 0.0))
        return result;

    const double slope = sxy / sxx;   // dB per sample
    if (!(slope < 0.0))
        return result;

    result.valid = true;
    result.t60_seconds = -60.0 / (slope * sample_rate);
    result.r_squared = (sxy * sxy) / (sxx * syy);
    result.fit_begin = begin;
    result.fit_end = end;
    return result;
}

} // namespace ciayn::dsp
