#include "models/pec_model.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

using astro_mount::models::PECData;
using astro_mount::models::PECModel;

TEST(PECModelTest, StartTrainingSanitizesInvalidPeriodAndRate) {
    PECModel model;

    model.startTraining(0.0, 0.0);
    auto data = model.getData();
    EXPECT_DOUBLE_EQ(data.worm_cycle_seconds, 638.0);
    EXPECT_DOUBLE_EQ(data.sample_rate_hz, 10.0);
    EXPECT_TRUE(std::isfinite(model.getTrainingProgress()));

    model.startTraining(std::numeric_limits<double>::quiet_NaN(), -5.0);
    data = model.getData();
    EXPECT_TRUE(std::isfinite(data.worm_cycle_seconds));
    EXPECT_GT(data.worm_cycle_seconds, 0.0);
    EXPECT_TRUE(std::isfinite(data.sample_rate_hz));
    EXPECT_GT(data.sample_rate_hz, 0.0);
    EXPECT_GE(model.getTrainingProgress(), 0.0);
    EXPECT_LE(model.getTrainingProgress(), 100.0);
}

TEST(PECModelTest, CorrectionAtTimeNeverDividesByZero) {
    PECModel model;

    PECData data;
    data.worm_cycle_seconds = 0.0;  // invalid on purpose
    data.sample_rate_hz = 0.0;
    data.error_samples = {1.0, 2.0, 3.0};
    data.harmonic_amplitudes = {5.0};
    data.harmonic_phases = {0.0};
    data.rms_error_arcsec = 1.0;
    data.peak_error_arcsec = 1.0;
    data.trained = true;

    model.setData(data);
    model.setEnabled(true);

    const double correction = model.getCorrectionAtTime(123.4);
    EXPECT_TRUE(std::isfinite(correction));

    const auto sanitized = model.getData();
    EXPECT_GT(sanitized.worm_cycle_seconds, 0.0);
    EXPECT_GT(sanitized.sample_rate_hz, 0.0);
}

TEST(PECModelTest, RmsIsComputedAboutTheMean) {
    PECModel model;
    model.startTraining(10.0, 10.0);  // 3 cycles at 10 Hz

    constexpr double kBiasArcsec = 3600.0;
    constexpr double kRippleArcsec = 1.0;
    for (int i = 0; i < 300; ++i) {
        const double error_arcsec =
            kBiasArcsec + ((i % 2) ? kRippleArcsec : -kRippleArcsec);
        model.addSample(0.0, 0.0, error_arcsec / 3600.0);
    }
    model.stopTraining(4);

    const auto data = model.getData();
    ASSERT_TRUE(data.trained);
    // The standard deviation is 1", not sqrt(mean(x^2)) ~ 3600".
    EXPECT_NEAR(data.rms_error_arcsec, kRippleArcsec, 1e-6);
    EXPECT_NEAR(data.peak_error_arcsec, kRippleArcsec, 1e-6);
}

TEST(PECModelTest, NonFiniteSamplesAreIgnored) {
    PECModel model;
    model.startTraining(60.0, 10.0);

    model.addSample(0.0, std::numeric_limits<double>::quiet_NaN(), 0.0);
    model.addSample(std::numeric_limits<double>::infinity(), 0.0, 0.0);
    model.addSample(0.0, 0.0, 1.0 / 3600.0);

    const auto data = model.getData();
    EXPECT_EQ(data.error_samples.size(), 1u);

    model.stopTraining(2);
    EXPECT_TRUE(model.isTrained());
    EXPECT_TRUE(std::isfinite(model.getRMSError()));
    EXPECT_TRUE(std::isfinite(model.getPeakError()));
}

TEST(PECModelTest, FundamentalHarmonicIsRecovered) {
    PECModel model;
    constexpr double kCycleSeconds = 60.0;
    constexpr double kSampleRateHz = 10.0;
    constexpr int kSamplesPerCycle = 600;
    constexpr double kAmplitudeArcsec = 5.0;
    constexpr double kBiasArcsec = 100.0;

    model.startTraining(kCycleSeconds, kSampleRateHz);
    for (int i = 0; i < kSamplesPerCycle * 3; ++i) {
        const double phase =
            2.0 * M_PI * static_cast<double>(i % kSamplesPerCycle) /
            static_cast<double>(kSamplesPerCycle);
        const double error_arcsec =
            kBiasArcsec + kAmplitudeArcsec * std::sin(phase);
        model.addSample(0.0, 0.0, error_arcsec / 3600.0);
    }
    model.stopTraining(4);

    const auto data = model.getData();
    ASSERT_TRUE(data.trained);
    ASSERT_GE(data.harmonic_amplitudes.size(), 2u);
    ASSERT_EQ(data.harmonic_amplitudes.size(), data.harmonic_phases.size());

    EXPECT_NEAR(data.harmonic_amplitudes[0], kAmplitudeArcsec, 1e-6);
    EXPECT_LT(data.harmonic_amplitudes[1], 1e-6);
    EXPECT_NEAR(data.rms_error_arcsec,
                kAmplitudeArcsec / std::sqrt(2.0), 1e-3);

    model.setEnabled(true);
    // The fundamental correction peaks at phase 90 deg.
    EXPECT_NEAR(model.getCorrection(90.0), kAmplitudeArcsec, 1e-3);
    EXPECT_NEAR(model.getCorrection(270.0), -kAmplitudeArcsec, 1e-3);
}

TEST(PECModelTest, SetDataSanitizesMismatchedHarmonics) {
    PECModel model;

    PECData data;
    data.worm_cycle_seconds = std::numeric_limits<double>::quiet_NaN();
    data.sample_rate_hz = -1.0;
    data.error_samples = {1.0};
    data.harmonic_amplitudes = {
        1.0, std::numeric_limits<double>::quiet_NaN(), 2.0};
    data.harmonic_phases = {0.0, 1.0};  // 3 amplitudes vs 2 phases
    data.rms_error_arcsec = std::numeric_limits<double>::quiet_NaN();
    data.peak_error_arcsec = std::numeric_limits<double>::quiet_NaN();
    data.trained = true;

    model.setData(data);
    const auto sanitized = model.getData();

    EXPECT_EQ(sanitized.harmonic_amplitudes.size(),
              sanitized.harmonic_phases.size());
    EXPECT_TRUE(std::isfinite(sanitized.worm_cycle_seconds));
    EXPECT_GT(sanitized.worm_cycle_seconds, 0.0);
    EXPECT_TRUE(std::isfinite(sanitized.sample_rate_hz));
    EXPECT_GT(sanitized.sample_rate_hz, 0.0);
    EXPECT_TRUE(std::isfinite(sanitized.rms_error_arcsec));
    EXPECT_TRUE(std::isfinite(sanitized.peak_error_arcsec));

    model.setEnabled(true);
    EXPECT_TRUE(std::isfinite(model.getCorrectionAtTime(1.0)));
    EXPECT_TRUE(std::isfinite(model.getCorrection(123.0)));
}
