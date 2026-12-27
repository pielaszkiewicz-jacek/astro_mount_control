#include "models/pec_model.h"
#include <cmath>
#include <algorithm>
#include <limits>
#include <numeric>
#include <utility>

namespace astro_mount { namespace models {

namespace {

constexpr double kDefaultWormCycleSeconds = 638.0;
constexpr double kDefaultSampleRateHz = 10.0;
// Bounds that keep the DFT/target-sample arithmetic finite and meaningful.
constexpr double kMaxWormCycleSeconds = 7.0 * 86400.0;  // one week
constexpr double kMaxSampleRateHz = 10000.0;
constexpr int kMaxHarmonics = 64;

/// Replace non-finite / non-positive values with the safe default.
double sanitizePositive(double value, double fallback, double upper_bound) {
    if (!std::isfinite(value) || value <= 0.0) return fallback;
    return std::min(value, upper_bound);
}

} // namespace

PECModel::PECModel() = default;

void PECModel::startTraining(double worm_cycle_s, double sample_rate,
                             int duration_cycles) {
    // A zero/negative/NaN period would later divide by zero in
    // getCorrectionAtTime(), and a zero sample rate would make the DFT
    // denominator inf.  Clamp to documented, finite operating ranges.
    data_.worm_cycle_seconds =
        sanitizePositive(worm_cycle_s, kDefaultWormCycleSeconds, kMaxWormCycleSeconds);
    data_.sample_rate_hz =
        sanitizePositive(sample_rate, kDefaultSampleRateHz, kMaxSampleRateHz);
    data_.error_samples.clear();
    data_.harmonic_amplitudes.clear();
    data_.harmonic_phases.clear();
    data_.peak_error_arcsec = 0.0;
    data_.rms_error_arcsec = 0.0;
    data_.trained = false;
    training_ = true;
    samples_collected_ = 0;

    // `duration_cycles` worm cycles at the configured cadence.  Compute in
    // double and clamp before the int32 cast (a huge product is undefined
    // behaviour on cast).
    const int cycles = std::max(1, duration_cycles);
    const double requested_samples =
        data_.worm_cycle_seconds * data_.sample_rate_hz * static_cast<double>(cycles);
    const double clamped_samples = std::clamp(
        requested_samples, 1.0, static_cast<double>(std::numeric_limits<int32_t>::max()));
    target_samples_ = static_cast<int32_t>(clamped_samples);
}

void PECModel::addSample(double position_deg, double expected_deg, double actual_deg) {
    if (!training_) return;
    // Reject non-finite inputs instead of poisoning the whole training set
    // (a single NaN previously made RMS/peak/harmonics all NaN).
    if (!std::isfinite(position_deg) || !std::isfinite(expected_deg) ||
        !std::isfinite(actual_deg)) {
        return;
    }
    double error = actual_deg - expected_deg;  // Error in degrees
    double error_arcsec = error * 3600.0;      // Convert to arcseconds
    if (!std::isfinite(error_arcsec)) return;
    data_.error_samples.push_back(error_arcsec);
    samples_collected_++;
}

void PECModel::stopTraining(int num_harmonics) {
    if (!training_) return;
    training_ = false;

    if (data_.error_samples.empty()) {
        data_.trained = false;
        data_.peak_error_arcsec = 0.0;
        data_.rms_error_arcsec = 0.0;
        return;
    }

    // Statistics.  RMS must be measured about the MEAN (standard deviation):
    // the previous sqrt(mean(x^2)) mixed the DC offset into the noise figure,
    // so a constant 3600" bias reported RMS = 3600" instead of 0.
    const double count = static_cast<double>(data_.error_samples.size());
    const double sum = std::accumulate(data_.error_samples.begin(),
                                       data_.error_samples.end(), 0.0);
    const double mean = sum / count;

    double sum_sq = 0.0;
    double peak = 0.0;
    for (double sample : data_.error_samples) {
        const double deviation = sample - mean;
        sum_sq += deviation * deviation;
        peak = std::max(peak, std::abs(deviation));
    }
    data_.rms_error_arcsec = std::sqrt(sum_sq / count);
    data_.peak_error_arcsec = peak;

    performFFT(num_harmonics);
    data_.trained = true;
}

double PECModel::getCorrection(double worm_phase_deg) const {
    if (!enabled_ || !data_.trained) return 0.0;
    if (!std::isfinite(worm_phase_deg)) return 0.0;
    return reconstructCorrection(worm_phase_deg);
}

double PECModel::getCorrectionAtTime(double time_since_ref) const {
    if (!enabled_ || !data_.trained) return 0.0;
    if (!std::isfinite(time_since_ref)) return 0.0;
    const double cycle = data_.worm_cycle_seconds;
    if (!std::isfinite(cycle) || cycle <= 0.0) {
        // setData()/startTraining() sanitise the period, but a caller-built
        // PECData could still slip through; never divide by zero here.
        return 0.0;
    }
    double phase = std::fmod(time_since_ref / cycle * 360.0, 360.0);
    if (phase < 0.0) phase += 360.0;
    if (!std::isfinite(phase)) return 0.0;
    return reconstructCorrection(phase);
}

void PECModel::setData(const PECData& data) {
    data_ = data;

    // Defensive sanitation for data loaded from JSON / older files.
    data_.worm_cycle_seconds = sanitizePositive(
        data_.worm_cycle_seconds, kDefaultWormCycleSeconds, kMaxWormCycleSeconds);
    data_.sample_rate_hz = sanitizePositive(
        data_.sample_rate_hz, kDefaultSampleRateHz, kMaxSampleRateHz);

    // Amplitudes and phases are consumed pairwise by reconstructCorrection();
    // mismatched or non-finite arrays must not produce NaN corrections.
    const size_t harmonics =
        std::min(data_.harmonic_amplitudes.size(), data_.harmonic_phases.size());
    std::vector<double> amplitudes;
    std::vector<double> phases;
    amplitudes.reserve(harmonics);
    phases.reserve(harmonics);
    for (size_t k = 0; k < harmonics; ++k) {
        const double amplitude = data_.harmonic_amplitudes[k];
        const double phase = data_.harmonic_phases[k];
        if (!std::isfinite(amplitude) || !std::isfinite(phase)) continue;
        amplitudes.push_back(amplitude);
        phases.push_back(phase);
    }
    data_.harmonic_amplitudes = std::move(amplitudes);
    data_.harmonic_phases = std::move(phases);

    if (!std::isfinite(data_.rms_error_arcsec)) data_.rms_error_arcsec = 0.0;
    if (!std::isfinite(data_.peak_error_arcsec)) data_.peak_error_arcsec = 0.0;
    data_.trained = data_.trained &&
                    std::isfinite(data_.rms_error_arcsec) &&
                    std::isfinite(data_.peak_error_arcsec);
    enabled_ = data_.trained;
}

double PECModel::getTrainingProgress() const {
    if (target_samples_ <= 0) return 0.0;
    const double progress =
        100.0 * static_cast<double>(samples_collected_) /
        static_cast<double>(target_samples_);
    if (!std::isfinite(progress)) return 0.0;
    return std::clamp(progress, 0.0, 100.0);
}

void PECModel::performFFT(int num_harmonics) {
    // Extract harmonics by DFT over ONE worm cycle, coherently averaged over
    // all recorded cycles (training collects 3 worm cycles).
    //
    // The basis is evaluated against the worm-cycle phase directly:
    //     theta = 2π·k·(i mod samples_per_cycle)/samples_per_cycle
    // so harmonic k has exactly k cycles within the integration window (no
    // spectral leakage) and the phase matches reconstructCorrection().
    const size_t N = data_.error_samples.size();
    if (N == 0) {
        data_.harmonic_amplitudes.clear();
        data_.harmonic_phases.clear();
        return;
    }

    const double T = data_.worm_cycle_seconds;
    const double fs = data_.sample_rate_hz;
    if (!std::isfinite(T) || T <= 0.0 || !std::isfinite(fs) || fs <= 0.0) {
        data_.harmonic_amplitudes.clear();
        data_.harmonic_phases.clear();
        return;
    }

    double samples_per_cycle_d =
        std::round(T * fs);
    if (!std::isfinite(samples_per_cycle_d) || samples_per_cycle_d < 1.0 ||
        samples_per_cycle_d > static_cast<double>(N)) {
        // Degenerate config or less than one cycle of data: use the whole
        // buffer as the integration window.
        samples_per_cycle_d = static_cast<double>(N);
    }
    const size_t samples_per_cycle =
        static_cast<size_t>(samples_per_cycle_d);
    if (samples_per_cycle == 0) {
        data_.harmonic_amplitudes.clear();
        data_.harmonic_phases.clear();
        return;
    }

    size_t num_cycles = N / samples_per_cycle;
    if (num_cycles == 0) num_cycles = 1;

    // A DFT cannot resolve harmonics above Nyquist; also reject negative and
    // absurdly large requests (vector::resize(-1) would throw length_error).
    const int nyquist_limit =
        std::max(1, static_cast<int>(samples_per_cycle / 2));
    const int harmonics = std::clamp(num_harmonics, 1,
                                     std::min(kMaxHarmonics, nyquist_limit));

    data_.harmonic_amplitudes.assign(static_cast<size_t>(harmonics), 0.0);
    data_.harmonic_phases.assign(static_cast<size_t>(harmonics), 0.0);

    for (int k = 1; k <= harmonics; ++k) {
        double sum_sin = 0.0;
        double sum_cos = 0.0;
        size_t cycles_used = 0;

        for (size_t c = 0; c < num_cycles; ++c) {
            const size_t base = c * samples_per_cycle;
            if (base >= N) break;
            const size_t cnt = std::min(samples_per_cycle, N - base);
            if (cnt == 0) continue;

            double c_sum_sin = 0.0;
            double c_sum_cos = 0.0;
            for (size_t i = 0; i < cnt; ++i) {
                const double theta =
                    2.0 * M_PI * k * static_cast<double>(i) /
                    static_cast<double>(samples_per_cycle);
                c_sum_sin += data_.error_samples[base + i] * std::sin(theta);
                c_sum_cos += data_.error_samples[base + i] * std::cos(theta);
            }
            // Normalise by the actual number of points in this (possibly
            // partial) cycle so a truncated final cycle does not bias the
            // amplitude downward.
            sum_sin += c_sum_sin / static_cast<double>(cnt);
            sum_cos += c_sum_cos / static_cast<double>(cnt);
            ++cycles_used;
        }

        if (cycles_used == 0) continue;
        const double per_cycle = static_cast<double>(cycles_used);
        const double mean_sin = sum_sin / per_cycle;
        const double mean_cos = sum_cos / per_cycle;

        // 2/M normalisation for an M-point DFT of a real signal.
        double amplitude =
            2.0 * std::sqrt(mean_sin * mean_sin + mean_cos * mean_cos);
        double phase = std::atan2(-mean_cos, mean_sin);
        if (!std::isfinite(amplitude)) amplitude = 0.0;
        if (!std::isfinite(phase)) phase = 0.0;
        data_.harmonic_amplitudes[static_cast<size_t>(k - 1)] = amplitude;
        data_.harmonic_phases[static_cast<size_t>(k - 1)] = phase;
    }
}

double PECModel::reconstructCorrection(double phase_deg) const {
    if (!std::isfinite(phase_deg)) return 0.0;
    const double phase_rad = phase_deg * M_PI / 180.0;
    const size_t harmonics =
        std::min(data_.harmonic_amplitudes.size(), data_.harmonic_phases.size());
    double correction = 0.0;
    for (size_t k = 0; k < harmonics; ++k) {
        const double amplitude = data_.harmonic_amplitudes[k];
        const double phase = data_.harmonic_phases[k];
        if (!std::isfinite(amplitude) || !std::isfinite(phase)) continue;
        correction += amplitude *
                      std::sin((static_cast<double>(k) + 1.0) * phase_rad + phase);
    }
    return std::isfinite(correction) ? correction : 0.0;
}

}} // namespace
