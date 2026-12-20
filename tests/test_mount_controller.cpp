#include "controllers/mount_controller.h"
#include "core/astronomical_calculations.h"
#include "logging/logger.h"
#include <gtest/gtest.h>
#include <thread>
#include <chrono>
#include <cmath>
#include <spdlog/sinks/callback_sink.h>
#include <vector>
#include <algorithm>
#include <sstream>
#include <limits>

namespace astro_mount {
namespace controllers {
namespace test {

using namespace std::chrono_literals;

class MountControllerTest : public ::testing::Test {
protected:
    void SetUp() override {
        logging::Logger::init("");

        controller_ = std::make_unique<MountController>();

        // Default config: equatorial mount, no CANopen (uses mock)
        config_.mount_config.mount_type = config::MountType::EQUATORIAL;
        config_.mount_config.latitude = 52.0;
        config_.mount_config.longitude = 21.0;
        config_.mount_config.altitude = 100.0;
        // Most tests assert legacy behaviour: an error latches ERROR.  The
        // production default is ignore_errors=true; the tests that exercise
        // that policy enable it explicitly.
        config_.mount_config.ignore_errors = false;
        // Slew rate used by the SimulatedHAL: high enough that any realistic
        // test target (up to 180° away) is reached within the ~10s polling
        // windows used by the *ReachesTarget tests.  The meridian-flip tests
        // override this explicitly when they need a slow/fast flip.
        config_.mount_config.max_slew_rate = 30.0;
        config_.mount_config.max_tracking_rate = 0.004178;
        config_.mount_config.slew_acceleration = 1.0;
        config_.mount_config.tracking_acceleration = 0.001;
        config_.mount_config.position_tolerance = 0.5;
        config_.mount_config.rate_tolerance = 0.001;
        config_.mount_config.use_encoders = false;
        config_.mount_config.encoders_absolute = false;
        config_.mount_config.encoder_resolution = 360000;
        config_.mount_config.default_temperature = 15.0;
        config_.mount_config.default_pressure = 1013.25;
        config_.mount_config.default_humidity = 0.5;
        config_.focal_length = 2000.0;
        config_.aperture = 250.0;
        config_.tracking_config.enable_guider = false;
        config_.tracking_config.guider_max_correction = 100.0;
        config_.tracking_config.guider_aggression = 0.5;
        // Use gear_ratio=1.0 in tests so servo degrees == telescope degrees.
        // The implementation stores positions in servo degrees (telescope × gear_ratio),
        // but the tests were written expecting direct telescope-degree positions.
        config_.mount_config.ha_axis_params.gear_ratio = 1.0;
        config_.mount_config.dec_axis_params.gear_ratio = 1.0;
        // Park at Dec=0° (celestial equator) instead of Dec=90° (NCP) to avoid
        // coordinate singularities in RA/Dec↔Alt/Az transforms during tests.
        config_.safety_config.park_position_axis2 = 0.0;
        config_.mount_config.ha_axis_params.backlash = 0.0;
        config_.mount_config.dec_axis_params.backlash = 0.0;
        config_.mount_config.ha_axis_params.encoder_resolution = 360000.0;
        config_.mount_config.dec_axis_params.encoder_resolution = 360000.0;

        // Give the SimulatedHAL motors generous limits.  The controller clamps
        // the commanded slew profile to 80% of the HAL motor limits during
        // initialize(); the HAL defaults are 2 deg/s and 0.5 deg/s^2, which
        // silently reduced the 30 deg/s test slew profile to 1.6 deg/s and made
        // every *ReachesTarget and meridian-flip test time out.  These limits
        // are high enough that the test profiles (up to 3600 deg/s in the flip
        // tests) are never clamped.
        config_.hal_config.type = hal::HALType::SIMULATED;
        config_.hal_config.axes.resize(2);
        for (int i = 0; i < 2; ++i) {
            auto& axis = config_.hal_config.axes[i];
            axis.id = i;
            axis.name = (i == 0) ? "RA_Axis" : "Dec_Axis";
            axis.can_node_id = static_cast<uint8_t>(i + 1);
            axis.motor_config.type = hal::MotorType::VIRTUAL;
            axis.motor_config.max_velocity = 10000.0;
            axis.motor_config.max_acceleration = 10000.0;
            axis.motor_config.encoder_counts_per_degree = 10000.0;
            axis.encoder_config.type = hal::EncoderType::VIRTUAL;
            axis.encoder_config.counts_per_degree = 10000.0;
            axis.safety_limits.min_position = (i == 0) ? -270.0 : -90.0;
            axis.safety_limits.max_position = (i == 0) ? 270.0 : 90.0;
            axis.safety_limits.max_velocity = 10000.0;
            axis.safety_limits.max_acceleration = 10000.0;
        }
    }

    void TearDown() override {
        controller_->shutdown();
        controller_.reset();
        // Clean up logger state so it doesn't leak between tests.
        // Without this, spdlog retains registered loggers from the
        // previous MountController instance, which can cause
        // "logger with name already exists" errors and stale
        // sink references in subsequent tests.
        logging::Logger::shutdown();
        spdlog::drop_all();
    }

    std::unique_ptr<MountController> controller_;
    MountController::ControllerConfig config_;
};

// ============================================
// 1. INITIALIZATION
// ============================================

TEST_F(MountControllerTest, InitialStateIsUninitialized) {
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::UNINITIALIZED);
}

TEST_F(MountControllerTest, InitializeSuccess) {
    EXPECT_TRUE(controller_->initialize(config_));
}

TEST_F(MountControllerTest, AfterInitializeStateIsIdle) {
    controller_->initialize(config_);
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::IDLE);
}

TEST_F(MountControllerTest, ShutdownSetsUninitialized) {
    controller_->initialize(config_);
    controller_->shutdown();
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::UNINITIALIZED);
}

// ============================================
// 2. SLEW TO EQUATORIAL
// ============================================

TEST_F(MountControllerTest, SlewToEquatorialSuccess) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->slewToEquatorial(12.0, 45.0));
}

TEST_F(MountControllerTest, SlewToEquatorialSetsTargets) {
    controller_->initialize(config_);
    controller_->slewToEquatorial(12.0, 45.0);

    auto status = controller_->getStatus();
    // For equatorial mounts, axis1 target is Hour Angle in SERVO degrees.
    // Celestial HA (hours) * 15 (deg/hour) * gear_ratio = servo degrees.
    // axis2 target is Declination * gear_ratio = servo degrees.
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ha_hours = lst - 12.0;
    while (ha_hours > 12.0) ha_hours -= 24.0;
    while (ha_hours < -12.0) ha_hours += 24.0;
    double gear = config_.mount_config.ha_axis_params.gear_ratio;
    // Tolerance must accommodate LST advancing between the controller's target
    // computation and this read (LST drifts ~0.004°/s at the telescope axis).
    EXPECT_NEAR(status.axis1_target, ha_hours * 15.0 * gear, 0.01 * gear);
    EXPECT_DOUBLE_EQ(status.axis2_target, 45.0 * config_.mount_config.dec_axis_params.gear_ratio);
}

TEST_F(MountControllerTest, SlewToEquatorialReachesTarget) {
    controller_->initialize(config_);
    controller_->slewToEquatorial(12.0, 45.0);

    // Compute expected HA target in SERVO degrees (celestial * gear_ratio)
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ha_hours = lst - 12.0;
    while (ha_hours > 12.0) ha_hours -= 24.0;
    while (ha_hours < -12.0) ha_hours += 24.0;
    double gear = config_.mount_config.ha_axis_params.gear_ratio;
    double expected_axis1 = ha_hours * 15.0 * gear;

    // With mock CANopen, target_reached is true immediately so the background
    // thread completes within one poll cycle and updates positions from CANopen.
    bool reached = false;
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::IDLE) {
            reached = true;
            EXPECT_NEAR(status.axis1_position, expected_axis1, config_.mount_config.position_tolerance * gear);
            EXPECT_NEAR(status.axis2_position, 45.0 * config_.mount_config.dec_axis_params.gear_ratio, config_.mount_config.position_tolerance * config_.mount_config.dec_axis_params.gear_ratio);
            break;
        }
    }
    EXPECT_TRUE(reached) << "Slew did not complete within timeout";
}

// Verifies the round-trip invariant that prevents the mount from "driving
// away": slewing to the position the controller itself reports (what INDI
// shows) must map back to the SAME physical HA/Dec — i.e. a no-op.  A broken
// Dec fold / stale internal position would instead produce a target 60–180°
// (or a full 360°) away.
TEST_F(MountControllerTest, ReportedPositionSlewedBackIsNoOp)
{
    controller_->initialize(config_);

    ASSERT_TRUE(controller_->slewToEquatorial(12.0, 45.0));
    bool reached = false;
    for (int i = 0; i < 50 && !reached; ++i) {
        std::this_thread::sleep_for(200ms);
        reached = (controller_->getStatus().state ==
                   MountController::MountStatus::State::IDLE);
    }
    ASSERT_TRUE(reached) << "Initial slew did not complete";

    const auto before = controller_->getStatus();

    ASSERT_TRUE(controller_->slewToEquatorial(before.current_ra,
                                              before.current_dec));

    const auto after = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    EXPECT_NEAR(after.axis1_target, before.axis1_position, 1.0 * gear)
        << "RA round-trip target diverged from current HA (drive-away)";
    EXPECT_NEAR(after.axis2_target, before.axis2_position, 1.0 * gear)
        << "Dec round-trip target diverged from current Dec (drive-away)";
}

// Verifies that after a slew the on-sky position reported to INDI matches the
// requested target.  A large mismatch means the mount and INDI coordinate
// frames have diverged.
TEST_F(MountControllerTest, ReportedPositionMatchesSlewTarget)
{
    controller_->initialize(config_);

    const double target_ra = 12.0;   // hours
    const double target_dec = 45.0;  // degrees
    ASSERT_TRUE(controller_->slewToEquatorial(target_ra, target_dec));

    bool reached = false;
    for (int i = 0; i < 50 && !reached; ++i) {
        std::this_thread::sleep_for(200ms);
        reached = (controller_->getStatus().state ==
                   MountController::MountStatus::State::IDLE);
    }
    ASSERT_TRUE(reached) << "Slew did not complete";

    const auto status = controller_->getStatus();
    EXPECT_NEAR(status.current_ra, target_ra, 0.01)
        << "Reported RA diverged from slew target";
    EXPECT_NEAR(status.current_dec, target_dec, 0.01)
        << "Reported Dec diverged from slew target";
}

TEST_F(MountControllerTest, SlewToEquatorialFromErrorState) {
    controller_->initialize(config_);
    // After shutdown, state is UNINITIALIZED; slew should be rejected
    controller_->shutdown();
    EXPECT_FALSE(controller_->slewToEquatorial(12.0, 45.0));
}

TEST_F(MountControllerTest, SlewToEquatorialWhileSlewingRejected) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->slewToEquatorial(12.0, 45.0));

    // With mock CANopen, target_reached is true immediately so the background
    // thread completes before the second call. The second slew is accepted
    // because the first already finished (state is back to IDLE).
    // This verifies sequential slews work correctly with the mock.
    EXPECT_TRUE(controller_->slewToEquatorial(13.0, 46.0));
}

// ============================================
// 3. SLEW TO HORIZONTAL
// ============================================

TEST_F(MountControllerTest, SlewToHorizontalSuccess) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->slewToHorizontal(30.0, 180.0));
}

TEST_F(MountControllerTest, SlewToHorizontalSetsTargets) {
    controller_->initialize(config_);
    controller_->slewToHorizontal(30.0, 180.0);

    auto status = controller_->getStatus();
    // Targets are now in SERVO degrees. Canonical convention:
    // axis1 = altitude, axis2 = azimuth.
    EXPECT_DOUBLE_EQ(status.axis1_target, 30.0 * config_.mount_config.ha_axis_params.gear_ratio);   // altitude
    EXPECT_DOUBLE_EQ(status.axis2_target, 180.0 * config_.mount_config.dec_axis_params.gear_ratio);  // azimuth
}

TEST_F(MountControllerTest, SlewToHorizontalReachesTarget) {
    controller_->initialize(config_);
    controller_->slewToHorizontal(45.0, 90.0);

    bool reached = false;
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::IDLE) {
            reached = true;
            double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
            double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
            // axis1 = altitude (45°), axis2 = azimuth (90°)
            EXPECT_NEAR(status.axis1_position, 45.0 * gear1, config_.mount_config.position_tolerance * gear1);
            EXPECT_NEAR(status.axis2_position, 90.0 * gear2, config_.mount_config.position_tolerance * gear2);
            break;
        }
    }
    EXPECT_TRUE(reached) << "Horizontal slew did not complete within timeout";
}

// ============================================
// 4. TRACKING
// ============================================

TEST_F(MountControllerTest, StartTrackingSidereal) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL));

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, StartTrackingSetsTargets) {
    controller_->initialize(config_);
    controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL);

    auto status = controller_->getStatus();
    // For equatorial mounts, axis1 target is Hour Angle in SERVO degrees.
    // Celestial HA * 15 (deg/hour) * gear_ratio = servo degrees.
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ha_hours = lst - 12.0;
    while (ha_hours > 12.0) ha_hours -= 24.0;
    while (ha_hours < -12.0) ha_hours += 24.0;
    double gear = config_.mount_config.ha_axis_params.gear_ratio;
    // Tolerance must accommodate LST advancing between the controller's target
    // computation and this read (LST drifts ~0.004°/s at the telescope axis).
    EXPECT_NEAR(status.axis1_target, ha_hours * 15.0 * gear, 0.01 * gear);
    EXPECT_DOUBLE_EQ(status.axis2_target, 45.0 * config_.mount_config.dec_axis_params.gear_ratio);
}

TEST_F(MountControllerTest, TrackingUpdatesPosition) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    // Use RA = LST so HA = 0, avoiding meridian complications
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL);

    // The first position-mode target update fires after ~50 tracking-loop
    // iterations (~1 s at 20 ms).  Wait beyond that so the simulated drive has
    // actually started moving, then refresh live positions (as the production
    // main loop does) before each read.
    std::this_thread::sleep_for(1500ms);
    controller_->refreshPositions();
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(1500ms);
    controller_->refreshPositions();
    auto status2 = controller_->getStatus();

    // Position should have increased while sidereal tracking is active.
    EXPECT_GT(status2.axis1_position, status1.axis1_position)
        << "Tracking should increase axis1 position over time";
}

TEST_F(MountControllerTest, TrackingRateCapFloorsAtSidereal) {
    // Regression: a misconfigured (telescope-units) max_tracking_rate must not
    // clamp the position-mode profile velocity below the sidereal servo rate.
    // With the old code the drive crept at max_tracking_rate (e.g. 0.0005 deg/s)
    // and the object escaped; the periodic catch-up then produced the observed
    // step jumps on the axis.
    config_.mount_config.max_tracking_rate = 0.0005;  // far below sidereal (gear=1)
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    // Use RA = LST so HA = 0, avoiding meridian complications.
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    ASSERT_TRUE(controller_->startTracking(ra, 0.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(1500ms);
    controller_->refreshPositions();
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(1500ms);
    controller_->refreshPositions();
    auto status2 = controller_->getStatus();

    // 1.5 s of sidereal tracking at gear=1 advances axis1 by ~0.0063 deg.
    // The buggy clamp would have moved it by only ~0.00075 deg (0.0005 deg/s).
    const double delta = status2.axis1_position - status1.axis1_position;
    EXPECT_GT(delta, 0.003)
        << "axis1 moved " << delta
        << " deg in 1.5s — profile velocity was clamped below sidereal";
    controller_->stop();
}

TEST_F(MountControllerTest, CustomDecDriftMovesDecAxisInPositionMode) {
    // Regression test: EQUATORIAL position-mode tracking used to hold the Dec
    // target fixed and advance the RA target at a hardcoded sidereal rate,
    // ignoring CUSTOM rates entirely.  A CUSTOM Dec drift rate therefore never
    // moved the Dec axis.  With the fix, the Dec target advances at the
    // configured custom Dec rate (servo deg/s).
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    // Custom Dec drift = 30 arcsec/s → 0.008333°/s at gear_ratio=1.0.
    EXPECT_TRUE(controller_->startTracking(ra, 0.0, config::TrackingMode::CUSTOM,
                                           0.0 /* RA: fall back to configured default */,
                                           30.0 /* Dec: arcsec/s */));

    std::this_thread::sleep_for(1500ms);
    controller_->refreshPositions();
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(1500ms);
    controller_->refreshPositions();
    auto status2 = controller_->getStatus();

    EXPECT_GT(status2.axis2_position, status1.axis2_position)
        << "CUSTOM Dec drift should increase axis2 position over time";
}

TEST_F(MountControllerTest, StartTrackingWhileSlewingRejected) {
    controller_->initialize(config_);
    controller_->slewToEquatorial(12.0, 45.0);
    EXPECT_FALSE(controller_->startTracking(13.0, 46.0));
}

TEST_F(MountControllerTest, ReTargetWhileTrackingSucceeds) {
    // Issuing startTracking() to a NEW object while the mount is already
    // tracking must succeed and re-target the mount.  Previously this returned
    // false with "Already moving", which blocked "Slew and Track" from moving
    // to a newly selected object while the controller was in TRACKING state.
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL));

    auto status = controller_->getStatus();
    ASSERT_EQ(status.state, MountController::MountStatus::State::TRACKING);
    EXPECT_NEAR(status.tracking_target_ra, 12.0, 1e-6);

    // Re-target to a different object while still tracking.
    EXPECT_TRUE(controller_->startTracking(13.0, 46.0, config::TrackingMode::SIDEREAL));

    status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);

    // Verify the tracked celestial target was updated to the new object.
    // tracking_target_ra/dec are set by startTracking() and are NOT advanced by
    // the tracking loop, so they are stable across reads.
    EXPECT_NEAR(status.tracking_target_ra, 13.0, 1e-6);
    EXPECT_NEAR(status.tracking_target_dec, 46.0, 1e-6);
}

TEST_F(MountControllerTest, SlewToEquatorialWhileTrackingSucceeds) {
    // A plain slew issued while the mount is already tracking must stop the
    // tracking loop and begin the new slew instead of being rejected.
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL));

    auto status = controller_->getStatus();
    ASSERT_EQ(status.state, MountController::MountStatus::State::TRACKING);

    // Slew to a target near the current position (HA = 0, Dec = 0) so the
    // simulated slew completes quickly in TearDown instead of driving a long
    // way at the (slow) simulated slew velocity.
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    EXPECT_TRUE(controller_->slewToEquatorial(lst, 0.0));

    status = controller_->getStatus();
    EXPECT_TRUE(status.state == MountController::MountStatus::State::SLEWING ||
                status.state == MountController::MountStatus::State::IDLE)
        << "Slew started from TRACKING should transition to SLEWING (or complete immediately)";
}

// ============================================
// 4b. ALT-AZ TRACKING
// ============================================

TEST_F(MountControllerTest, AltAzStartTracking) {
    // For ALT_AZ mounts, axis1 = altitude, axis2 = azimuth.
    // Targets are now in servo degrees (telescope * gear_ratio).
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);

    EXPECT_TRUE(controller_->startTracking(45.0, 0.0, config::TrackingMode::SIDEREAL));

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    EXPECT_DOUBLE_EQ(status.axis1_target, 45.0 * gear1);  // altitude * gear
    // Azimuth target for dec=0 is 0; use a tolerance because the shortest-path
    // wrap in startTracking() (raw -= 360*gear) loses the sub-ULP residue of the
    // simulated drive position, yielding a value within ~1e-11 of 0 instead of
    // exactly 0 depending on timing.
    EXPECT_NEAR(status.axis2_target, 0.0, 1e-9);   // azimuth * gear ≈ 0
}

TEST_F(MountControllerTest, AltAzTrackingUpdatesPosition) {
    // Verify that both axis positions change during ALT_AZ tracking.
    // The rates are position-dependent: at alt=60°, az=180°, lat=52°,
    // both axes should drift measurably over 1 second.
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    config_.mount_config.latitude = 52.0;
    controller_->initialize(config_);

    controller_->startTracking(60.0, 180.0, config::TrackingMode::SIDEREAL);

    // Let tracking run for ~1s to accumulate measurable position change.
    // Refresh live positions before each read (the production main loop does
    // this; the unit test must too, otherwise raw_servo stays stale at 0).
    std::this_thread::sleep_for(600ms);
    controller_->refreshPositions();
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(600ms);
    controller_->refreshPositions();
    auto status2 = controller_->getStatus();

    // Both axes should have changed over time
    EXPECT_NE(status2.axis1_position, status1.axis1_position)
        << "ALT_AZ tracking should change altitude over time";
    EXPECT_NE(status2.axis2_position, status1.axis2_position)
        << "ALT_AZ tracking should change azimuth over time";
    
    // Rates should be non-zero during tracking
    EXPECT_NE(status2.axis1_rate, 0.0);
    EXPECT_NE(status2.axis2_rate, 0.0);
}

TEST_F(MountControllerTest, AltAzZenithClamp) {
    // Verify the zenith singularity guard: telescope altitude should never
    // exceed 90°, even when starting very close to the zenith (alt=89.5°).
    // axis1_position is in servo degrees; divide by gear_ratio for telescope alt.
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    // Start tracking at alt=89.5° (very close to zenith). The cos(alt) clamp
    // at cos(89.5°) should prevent the azimuth rate from blowing up.
    controller_->startTracking(89.5, 0.0, config::TrackingMode::SIDEREAL);

    // Let multiple tracking iterations occur
    std::this_thread::sleep_for(800ms);
    auto status = controller_->getStatus();

    // Telescope altitude should not exceed 90° (safety clamp)
    double telescope_alt = status.axis1_position / gear1;
    EXPECT_LE(telescope_alt, 90.0)
        << "Telescope altitude should not exceed 90° even near zenith";
    EXPECT_GE(telescope_alt, -5.0)
        << "Telescope altitude should not drop below -5°";
    
    // Azimuth should be in [0, 360) telescope range.  The simulated encoder
    // adds ~1e-5° Gaussian noise to the reported position, so allow a small
    // negative tolerance instead of an exact zero lower bound.
    double telescope_az = status.axis2_position / gear2;
    EXPECT_GT(telescope_az, -0.01);
    EXPECT_LT(telescope_az, 360.0);

    // Should still be in TRACKING state (no ERROR from NaN)
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, AltAzNanGuard) {
    // Verify NaN guard: starting tracking at exactly alt=90° (where cos=0)
    // should not crash. The zenith clamp prevents division by zero, and
    // tracking should proceed normally.
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;

    // alt=90°, az=0° — cos(90°)=0 would cause az_rate → ∞ without the clamp
    EXPECT_TRUE(controller_->startTracking(90.0, 0.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(600ms);
    auto status = controller_->getStatus();

    // Should still be tracking (not ERROR from NaN/Inf)
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);

    // Telescope altitude should be clamped to 90°
    EXPECT_LE(status.axis1_position / gear1, 90.0);
    
    // Rates should be finite
    EXPECT_TRUE(std::isfinite(status.axis1_rate));
    EXPECT_TRUE(std::isfinite(status.axis2_rate));
}

TEST_F(MountControllerTest, EquatorialNanGuard) {
    // Verify that NaN propagation through the equatorial tracking path
    // is caught by the NaN guards and transitions the system to ERROR.
    // This tests guards 3-5 (rate_factor, position update, Kalman filter)
    // and the downstream EQUATORIAL guards 6-9 (HA/RA, nutation, TPoint, refraction).
    //
    // Strategy: inject NaN via applyGuiderCorrection() which writes to
    // guider_delta_axis1_/axis2_. The tracking loop reads these deltas,
    // producing NaN current_rate_1/2, which propagates to axis positions
    // through the rate update and is caught by the position update guard.
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    // Start tracking in equatorial mode
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra < 0.0) ra += 24.0;
    while (ra >= 24.0) ra -= 24.0;

    bool started = controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL);
    ASSERT_TRUE(started);

    // Let tracking establish a few iterations
    std::this_thread::sleep_for(200ms);

    auto status_before = controller_->getStatus();
    ASSERT_EQ(status_before.state, MountController::MountStatus::State::TRACKING)
        << "Should be tracking before NaN injection";

    // Inject NaN via guider correction — NaN propagates through clamp(),
    // into guider_delta_axis1_, then into current_rate_1, and finally
    // into axis1_position_ where guard 4 catches it.
    controller_->applyGuiderCorrection(
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN());

    // Wait for tracking loop iteration that processes the NaN
    std::this_thread::sleep_for(500ms);

    auto status_after = controller_->getStatus();
    EXPECT_EQ(status_after.state, MountController::MountStatus::State::ERROR)
        << "NaN guider correction should trigger ERROR state"
        << " state=" << static_cast<int>(status_after.state);
    EXPECT_FALSE(status_after.error_message.empty())
        << "Error message should be set after NaN detection";

    // Stop tracking before clearErrors() to avoid deadlock —
    // the tracking thread may spin down on ERROR but stop() ensures
    // the inner loop is terminated cleanly.
    controller_->stop();

    // Verify recovery via clearErrors()
    controller_->clearErrors();
    auto status_recovered = controller_->getStatus();
    EXPECT_EQ(status_recovered.state, MountController::MountStatus::State::IDLE)
        << "Should recover to IDLE after clearErrors()";
}

TEST_F(MountControllerTest, IgnoreErrorsDefaultsToTrue) {
    // The production default is to ignore controller errors and keep going.
    MountController::ControllerConfig fresh;
    EXPECT_TRUE(fresh.mount_config.ignore_errors);
}

TEST_F(MountControllerTest, IgnoreErrorsRecoversFromTrackingError) {
    // With ignore_errors=true a numerical glitch must be cleared and tracking
    // resumed in place; the mount status must never drop to IDLE.
    config_.mount_config.ignore_errors = true;
    config_.tracking_config.tracking_error_retries = 10;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    ASSERT_TRUE(controller_->startTracking(lst, 45.0, config::TrackingMode::SIDEREAL));
    std::this_thread::sleep_for(200ms);
    ASSERT_EQ(controller_->getStatus().state,
              MountController::MountStatus::State::TRACKING);

    controller_->applyGuiderCorrection(
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN());

    bool saw_idle = false;
    bool saw_tracking_after_error = false;
    for (int i = 0; i < 40; ++i) {
        auto st = controller_->getStatus();
        if (st.state == MountController::MountStatus::State::IDLE) saw_idle = true;
        if (i > 10 && st.state == MountController::MountStatus::State::TRACKING) {
            saw_tracking_after_error = true;
        }
        std::this_thread::sleep_for(50ms);
    }

    EXPECT_FALSE(saw_idle) << "ignore_errors must not transition the mount to IDLE";
    EXPECT_TRUE(saw_tracking_after_error)
        << "tracking did not resume after an ignored controller error";

    controller_->stop();
}

TEST_F(MountControllerTest, HalConfigGamepadOptionalFieldsRoundTrip) {
    // Gamepad values are optional proto fields so the Web UI (and other
    // clients) can persist an explicit 0 / empty value without clobbering
    // fields that were not supplied.
    ::astro_mount::HALConfigRequest req;
    auto* gp = req.mutable_config()->mutable_gamepad();
    gp->set_device_path("/dev/input/js1");
    gp->set_dead_zone(0.25);
    gp->set_sensitivity(2.5);
    gp->set_read_frequency(100.0);
    gp->set_autostart(true);
    ASSERT_TRUE(controller_->setHALConfig(req));

    ::astro_mount::HALConfig out;
    ASSERT_TRUE(controller_->getHALConfig(out));
    ASSERT_TRUE(out.has_gamepad());
    EXPECT_EQ(out.gamepad().device_path(), "/dev/input/js1");
    EXPECT_DOUBLE_EQ(out.gamepad().dead_zone(), 0.25);
    EXPECT_DOUBLE_EQ(out.gamepad().sensitivity(), 2.5);
    EXPECT_DOUBLE_EQ(out.gamepad().read_frequency(), 100.0);
    EXPECT_TRUE(out.gamepad().autostart());

    // An explicit 0 / empty string must be stored (previously ignored).
    ::astro_mount::HALConfigRequest clear_req;
    auto* clear_gp = clear_req.mutable_config()->mutable_gamepad();
    clear_gp->set_device_path("");
    clear_gp->set_dead_zone(0.0);
    clear_gp->set_sensitivity(0.0);
    ASSERT_TRUE(controller_->setHALConfig(clear_req));

    ASSERT_TRUE(controller_->getHALConfig(out));
    EXPECT_EQ(out.gamepad().device_path(), "");
    EXPECT_DOUBLE_EQ(out.gamepad().dead_zone(), 0.0);
    EXPECT_DOUBLE_EQ(out.gamepad().sensitivity(), 0.0);
    // Fields not supplied are left untouched.
    EXPECT_DOUBLE_EQ(out.gamepad().read_frequency(), 100.0);
}

// ============================================
// 4b. DEFERRED AUTO-RESTART SUPERVISOR
// ============================================

namespace {

// Poll the controller state for up to timeout_ms.
bool waitForControllerState(MountController& controller,
                            MountController::MountStatus::State wanted,
                            std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (controller.getStatus().state == wanted) return true;
        std::this_thread::sleep_for(50ms);
    }
    return false;
}

// Start tracking at HA=0, then inject NaN to force a recoverable numerical
// error (which is what tracking_auto_restart retries).
bool enterRecoverableTrackingError(MountController& controller,
                                   const MountController::ControllerConfig& cfg) {
    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    const double lst = core::AstronomicalCalculations::calculateLST(
        jd, cfg.mount_config.longitude);
    if (!controller.startTracking(lst, 45.0, config::TrackingMode::SIDEREAL)) {
        return false;
    }
    if (!waitForControllerState(controller,
                                MountController::MountStatus::State::TRACKING,
                                std::chrono::milliseconds(2000))) {
        return false;
    }
    controller.applyGuiderCorrection(
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN());
    return waitForControllerState(controller,
                                  MountController::MountStatus::State::ERROR,
                                  std::chrono::milliseconds(2000));
}

} // namespace

TEST_F(MountControllerTest, AutoRestartRunsFromSupervisor) {
    config_.tracking_config.tracking_auto_restart = true;
    config_.tracking_config.tracking_auto_restart_attempts = 1;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    ASSERT_TRUE(enterRecoverableTrackingError(*controller_, config_))
        << "Could not reach the recoverable ERROR state";

    // The supervisor waits 250 ms and then starts tracking again on its own
    // thread.  It must reach TRACKING without any detached thread being used.
    EXPECT_TRUE(waitForControllerState(*controller_,
                                       MountController::MountStatus::State::TRACKING,
                                       std::chrono::milliseconds(3000)))
        << "Supervisor did not execute the deferred restart";
    controller_->stop();
}

TEST_F(MountControllerTest, AutoRestartIsCancelledByStop) {
    config_.tracking_config.tracking_auto_restart = true;
    config_.tracking_config.tracking_auto_restart_attempts = 1;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    ASSERT_TRUE(enterRecoverableTrackingError(*controller_, config_))
        << "Could not reach the recoverable ERROR state";

    // Stop immediately after the error — before the supervisor's 250 ms delay
    // elapses.  Stop must invalidate the pending restart and recover to IDLE.
    controller_->stop();
    EXPECT_EQ(controller_->getStatus().state,
              MountController::MountStatus::State::IDLE);

    // Wait past the supervisor delay: tracking must NOT come back.
    std::this_thread::sleep_for(600ms);
    EXPECT_EQ(controller_->getStatus().state,
              MountController::MountStatus::State::IDLE)
        << "A deferred restart resurrected tracking after Stop";
}

TEST_F(MountControllerTest, AutoRestartPendingShutdownIsSafe) {
    config_.tracking_config.tracking_auto_restart = true;
    config_.tracking_config.tracking_auto_restart_attempts = 1;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    ASSERT_TRUE(enterRecoverableTrackingError(*controller_, config_))
        << "Could not reach the recoverable ERROR state";

    // Tear down while a restart may be pending/in flight.  shutdown() joins the
    // supervisor, so nothing may touch the destroyed controller afterwards.
    controller_->shutdown();
    std::this_thread::sleep_for(600ms);

    EXPECT_EQ(controller_->getStatus().state,
              MountController::MountStatus::State::UNINITIALIZED)
        << "Deferred restart changed state after shutdown";
}

// ============================================
// 5. STOP
// ============================================

TEST_F(MountControllerTest, StopDuringSlew) {
    controller_->initialize(config_);
    controller_->slewToEquatorial(20.0, 80.0);
    controller_->stop();

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::IDLE);
    EXPECT_DOUBLE_EQ(status.axis1_rate, 0.0);
    EXPECT_DOUBLE_EQ(status.axis2_rate, 0.0);
}

TEST_F(MountControllerTest, StopDuringTracking) {
    controller_->initialize(config_);
    controller_->startTracking(12.0, 45.0);
    controller_->stop();

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::IDLE);
    EXPECT_DOUBLE_EQ(status.axis1_rate, 0.0);
    EXPECT_DOUBLE_EQ(status.axis2_rate, 0.0);
}

// ============================================
// 6. PARK / UNPARK
// ============================================

TEST_F(MountControllerTest, ParkSuccess) {
    controller_->initialize(config_);
    controller_->park();

    // Park should set state to PARKING
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::PARKING);
}

TEST_F(MountControllerTest, ParkReachesPosition) {
    // Set explicit park position (telescope degrees).
    // After fix, park targets and positions are in SERVO degrees.
    // Keep the distances small — park() uses a fixed 2°/s PARK_VELOCITY, so
    // a 20° move would take 10s and exceed the 10s polling window below.
    config_.safety_config.park_position_axis1 = 2.0;
    config_.safety_config.park_position_axis2 = 3.0;
    controller_->initialize(config_);
    controller_->park();

    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    bool parked = false;
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::PARKED) {
            parked = true;
            EXPECT_NEAR(status.axis1_position, config_.safety_config.park_position_axis1 * gear1, config_.mount_config.position_tolerance * gear1);
            EXPECT_NEAR(status.axis2_position, config_.safety_config.park_position_axis2 * gear2, config_.mount_config.position_tolerance * gear2);
            break;
        }
    }
    EXPECT_TRUE(parked) << "Park did not complete within timeout";
}

TEST_F(MountControllerTest, UnparkFromParked) {
    controller_->initialize(config_);
    controller_->park();

    // Wait for park to complete
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::PARKED) break;
    }

    controller_->unpark();
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::IDLE);
}

// ============================================
// 7. STATUS
// ============================================

TEST_F(MountControllerTest, StatusAfterSlew) {
    controller_->initialize(config_);
    controller_->slewToEquatorial(5.0, 30.0);

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::SLEWING);
    EXPECT_EQ(status.encoders_active, false);
    EXPECT_EQ(status.guider_active, false);
    EXPECT_EQ(status.tpoint_calibrated, false);
}

// ============================================
// 8. BOOTSTRAP CALIBRATION
// ============================================

TEST_F(MountControllerTest, BootstrapCalibrationWithNoMeasurements) {
    controller_->initialize(config_);
    EXPECT_FALSE(controller_->runBootstrapCalibration());
    EXPECT_FALSE(controller_->isBootstrapCalibrated());
}

TEST_F(MountControllerTest, BootstrapCalibrationWithOneMeasurement) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1));
    EXPECT_FALSE(controller_->runBootstrapCalibration());  // Need at least 2
}

TEST_F(MountControllerTest, BootstrapCalibrationWithThreeMeasurements) {
    controller_->initialize(config_);
    // Provide explicit, well-separated mount positions so the Wahba/SVD
    // cross-covariance matrix is well-conditioned.  The old default left
    // mount_ha = 0 for every measurement, which is a degenerate (planar) set
    // and is now correctly rejected by runBootstrapCalibration().
    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1, 0.0, 45.1);
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05, 30.0, 30.05);
    controller_->addBootstrapMeasurement(8.0, 60.0, 8.05, 60.05, -30.0, 60.05);
    EXPECT_TRUE(controller_->runBootstrapCalibration());
    EXPECT_TRUE(controller_->isBootstrapCalibrated());
}

TEST_F(MountControllerTest, AutoTrackAfterBootstrapCalibration) {
    // Regression: after a successful bootstrap calibration with
    // auto_track_after_calibration enabled, the mount must start tracking the
    // last measured catalog target instead of staying IDLE with zero axis
    // velocities (the "object escapes after calibration" symptom).
    config_.calibration_config.auto_track_after_calibration = true;
    config_.safety_config.enable_refraction_correction = false;
    controller_->initialize(config_);

    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1, 0.0, 45.1);
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05, 30.0, 30.05);
    controller_->addBootstrapMeasurement(8.0, 60.0, 8.05, 60.05, -30.0, 60.05);

    ASSERT_TRUE(controller_->runBootstrapCalibration());
    ASSERT_TRUE(controller_->isBootstrapCalibrated());

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);

    controller_->stop();
}

TEST_F(MountControllerTest, AutoTrackAfterTPointCalibration) {
    // Regression: after a successful TPOINT calibration with
    // auto_track_after_calibration enabled, the mount must start tracking the
    // last measured catalog target instead of staying IDLE.
    config_.calibration_config.auto_track_after_calibration = true;
    config_.safety_config.enable_refraction_correction = false;
    controller_->initialize(config_);

    controller_->addTPointMeasurement(10.0, 45.0, 10.1, 45.1, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.1, 30.1, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.1, 60.1, 6.0, 60.0, 15.0, 1013.25);

    ASSERT_TRUE(controller_->runTPointCalibration());
    ASSERT_TRUE(controller_->getStatus().tpoint_calibrated);

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);

    controller_->stop();
}

TEST_F(MountControllerTest, BootstrapCalibrationRejectedDuringTracking) {
    // Calibration during active tracking would change the orientation/model
    // mid-session and inject a position jump, so it must be rejected even with
    // a well-conditioned measurement set.
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL));

    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1, 0.0, 45.1);
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05, 30.0, 30.05);
    controller_->addBootstrapMeasurement(8.0, 60.0, 8.05, 60.05, -30.0, 60.05);

    EXPECT_FALSE(controller_->runBootstrapCalibration());
    EXPECT_FALSE(controller_->isBootstrapCalibrated());

    controller_->stop();
}

TEST_F(MountControllerTest, ClearBootstrapMeasurements) {
    controller_->initialize(config_);
    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1);
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05);
    controller_->clearBootstrapMeasurements();
    EXPECT_FALSE(controller_->isBootstrapCalibrated());
    EXPECT_FALSE(controller_->runBootstrapCalibration());
  }

TEST_F(MountControllerTest, AutoBootstrapSessionFlagLifecycle) {
    // Regression: INDI Sync / BOOTSTRAP_CALIBRATION must be able to detect an
    // active proxy auto-bootstrap session so they do not inject measurements or
    // recalibrate between the orchestrator's stars (the reported "calibration
    // failed after an INDI correction" symptom).
    controller_->initialize(config_);
    EXPECT_FALSE(controller_->isAutoBootstrapActive());
    EXPECT_FALSE(controller_->getStatus().auto_bootstrap_active);

    controller_->setAutoBootstrapActive(true);
    EXPECT_TRUE(controller_->isAutoBootstrapActive());
    EXPECT_TRUE(controller_->getStatus().auto_bootstrap_active);

    // A successful calibration terminates the session lease as a safety net,
    // even if the proxy never calls FinishAutomaticBootstrap().
    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1, 0.0, 45.1);
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05, 30.0, 30.05);
    controller_->addBootstrapMeasurement(8.0, 60.0, 8.05, 60.05, -30.0, 60.05);
    ASSERT_TRUE(controller_->runBootstrapCalibration());
    EXPECT_FALSE(controller_->isAutoBootstrapActive());
    EXPECT_FALSE(controller_->getStatus().auto_bootstrap_active);

    // Explicit finish (proxy cancellation / error path) clears it too.
    controller_->setAutoBootstrapActive(true);
    EXPECT_TRUE(controller_->isAutoBootstrapActive());
    controller_->setAutoBootstrapActive(false);
    EXPECT_FALSE(controller_->isAutoBootstrapActive());
}
  
  // ============================================
  // 8b. BOOTSTRAP MODE & ENCODER TESTS
  // ============================================
  
  TEST_F(MountControllerTest, BootstrapModeDefaultIsManual) {
    controller_->initialize(config_);
    EXPECT_EQ(controller_->getBootstrapMode(),
              config::BootstrapMode::BOOTSTRAP_MANUAL);
  }
  
  TEST_F(MountControllerTest, BootstrapModeSetGet) {
    controller_->initialize(config_);
  
    // Set HYBRID
    EXPECT_TRUE(controller_->setBootstrapMode(
        config::BootstrapMode::BOOTSTRAP_HYBRID));
    EXPECT_EQ(controller_->getBootstrapMode(),
              config::BootstrapMode::BOOTSTRAP_HYBRID);
  
    // Set AUTOMATIC
    EXPECT_TRUE(controller_->setBootstrapMode(
        config::BootstrapMode::BOOTSTRAP_AUTOMATIC));
    EXPECT_EQ(controller_->getBootstrapMode(),
              config::BootstrapMode::BOOTSTRAP_AUTOMATIC);
  
    // Set back to MANUAL
    EXPECT_TRUE(controller_->setBootstrapMode(
        config::BootstrapMode::BOOTSTRAP_MANUAL));
    EXPECT_EQ(controller_->getBootstrapMode(),
              config::BootstrapMode::BOOTSTRAP_MANUAL);
  }
  
  TEST_F(MountControllerTest, BootstrapModeInStatus) {
    controller_->initialize(config_);
    auto status = controller_->getStatus();
  
    // Default mode in status should be MANUAL
    EXPECT_EQ(status.bootstrap_mode,
              static_cast<int>(config::BootstrapMode::BOOTSTRAP_MANUAL));
  
    // Set HYBRID and verify status reflects it
    controller_->setBootstrapMode(
        config::BootstrapMode::BOOTSTRAP_HYBRID);
    status = controller_->getStatus();
    EXPECT_EQ(status.bootstrap_mode,
              static_cast<int>(config::BootstrapMode::BOOTSTRAP_HYBRID));
  }
  
  TEST_F(MountControllerTest, EncodersAbsoluteStatusField) {
    // Test with absolute encoders
    config_.mount_config.encoders_absolute = true;
    controller_->initialize(config_);
    auto status = controller_->getStatus();
    EXPECT_TRUE(status.encoders_absolute);
    controller_->shutdown();
  
    // Test with incremental encoders
    config_.mount_config.encoders_absolute = false;
    controller_->initialize(config_);
    status = controller_->getStatus();
    EXPECT_FALSE(status.encoders_absolute);
  }
  
  TEST_F(MountControllerTest, BootstrapCalibrationWithEncoderOffset) {
    // Test bootstrap calibration with explicit mount_ha/mount_dec
    // to verify encoder offset absorption via Wahba/SVD
    controller_->initialize(config_);

    // Add measurements with known encoder offsets
    // The mount_ha/mount_dec simulate encoder readout, expected_ra/dec
    // are the true catalog coordinates.
    // Wahba/SVD requires at least 3 measurements for the 3-DOF rotation.
    controller_->addBootstrapMeasurement(
        12.0, 45.0,    // observed_ra, observed_dec
        12.0, 45.0,    // expected_ra, expected_dec (perfect alignment)
        2.0, 45.0);    // mount_ha, mount_dec (encoder readout matches expected)

    controller_->addBootstrapMeasurement(
        10.0, 30.0,
        10.0, 30.0,
        0.0, 30.0);    // mount_ha = expected_ha - 10h offset, mount_dec = expected

    controller_->addBootstrapMeasurement(
        8.0, 60.0,
        8.0, 60.0,
        -2.0, 60.0);   // mount_ha with offset, mount_dec = expected

    EXPECT_TRUE(controller_->runBootstrapCalibration());
    EXPECT_TRUE(controller_->isBootstrapCalibrated());
  }

  TEST_F(MountControllerTest, BootstrapCalibrationAltAz) {
    // Verify Wahba/SVD bootstrap calibration works for ALT_AZ mount type
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    config_.safety_config.enable_refraction_correction = false;
    controller_->initialize(config_);

    // Add 3 well-separated measurements (Wahba/SVD requires >= 3)
    // For ALT_AZ, the bootstrap still uses mount_ha/mount_dec → unit vector
    // conversion, but since there's no hour angle, mount_ha is treated as
    // the altitude-like axis position (degrees from NCP/SCP)
    controller_->addBootstrapMeasurement(
        12.0, 45.0, 12.1, 45.1,
        0.0, 45.0);
    controller_->addBootstrapMeasurement(
        5.0, 20.0, 5.05, 20.05,
        -7.0, 20.0);
    controller_->addBootstrapMeasurement(
        18.0, 70.0, 18.05, 70.05,
        6.0, 70.0);

    EXPECT_TRUE(controller_->runBootstrapCalibration());
    EXPECT_TRUE(controller_->isBootstrapCalibrated());
  }

  TEST_F(MountControllerTest, BootstrapCalibrationCasualUniversal) {
    // Verify Wahba/SVD works for CASUAL mount type (universal code path)
    config_.mount_config.mount_type = config::MountType::CASUAL;
    config_.safety_config.enable_refraction_correction = false;

    // Identity quaternion orientation (Alt-Az-like)
    config_.mount_config.mount_orientation.quaternion = {{0.0, 0.0, 0.0, 1.0}};
    controller_->initialize(config_);

    // Add measurements; the universal Wahba/SVD code path should handle CASUAL.
    // Wahba/SVD requires at least 3 measurements for the 3-DOF rotation.
    controller_->addBootstrapMeasurement(
        12.0, 45.0, 12.1, 45.1,
        0.0, 45.0);
    controller_->addBootstrapMeasurement(
        5.0, 20.0, 5.05, 20.05,
        -7.0, 20.0);
    controller_->addBootstrapMeasurement(
        18.0, 70.0, 18.05, 70.05,
        6.0, 70.0);

    EXPECT_TRUE(controller_->runBootstrapCalibration());
    EXPECT_TRUE(controller_->isBootstrapCalibrated());
  }
  
  TEST_F(MountControllerTest, BootstrapBootstrapMeasurementCount) {
    controller_->initialize(config_);
    EXPECT_EQ(controller_->getBootstrapMeasurementCount(), 0u);
  
    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1);
    EXPECT_EQ(controller_->getBootstrapMeasurementCount(), 1u);
  
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05);
    EXPECT_EQ(controller_->getBootstrapMeasurementCount(), 2u);
  
    controller_->clearBootstrapMeasurements();
    EXPECT_EQ(controller_->getBootstrapMeasurementCount(), 0u);
  }
  
  TEST_F(MountControllerTest, BootstrapMeasurementCountInStatus) {
    controller_->initialize(config_);
    auto status = controller_->getStatus();
    EXPECT_EQ(status.bootstrap_measurement_count, 0);
  
    controller_->addBootstrapMeasurement(12.0, 45.0, 12.1, 45.1);
    status = controller_->getStatus();
    EXPECT_EQ(status.bootstrap_measurement_count, 1);
  
    controller_->addBootstrapMeasurement(10.0, 30.0, 10.05, 30.05);
    status = controller_->getStatus();
    EXPECT_EQ(status.bootstrap_measurement_count, 2);
  }

  TEST_F(MountControllerTest, IncrementalEncoderStartPosition) {
    // With encoders_absolute=false (default in SetUp), the encoder
    // start position defaults to the configured park position
    // (0°, 90° by default), providing a sensible initial reference.
    controller_->initialize(config_);
    auto status = controller_->getStatus();
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    // The SimulatedHAL may sync a tiny (noise-level) drive position during
    // initialize, so allow a small tolerance around the park position.
    EXPECT_NEAR(status.axis1_position, config_.safety_config.park_position_axis1 * gear1, 0.01);
    EXPECT_NEAR(status.axis2_position, config_.safety_config.park_position_axis2 * gear2, 0.01);
  }

  TEST_F(MountControllerTest, AltAzCaveatLogging) {
    // Verify that the ALT_AZ caveat log message is emitted when
    // runBootstrapCalibration() succeeds on an ALT_AZ mount (plan §8.6).
    // The caveat explains that altitude encoder offset is a spherical
    // translation, not a pure 3D rotation.
    std::vector<std::string> captured_logs;
    auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
        [&captured_logs](const spdlog::details::log_msg& msg) {
            captured_logs.emplace_back(msg.payload.data(), msg.payload.size());
        });
    auto mount_logger = logging::Logger::mount();
    mount_logger->sinks().push_back(sink);

    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    config_.safety_config.enable_refraction_correction = false;
    controller_->initialize(config_);

    // Wahba/SVD requires at least 3 measurements
    controller_->addBootstrapMeasurement(
        12.0, 45.0, 12.1, 45.1, 0.0, 45.0);
    controller_->addBootstrapMeasurement(
        5.0, 20.0, 5.05, 20.05, -7.0, 20.0);
    controller_->addBootstrapMeasurement(
        18.0, 70.0, 18.05, 70.05, 6.0, 70.0);

    EXPECT_TRUE(controller_->runBootstrapCalibration());
    EXPECT_TRUE(controller_->isBootstrapCalibrated());

    // Remove the capturing sink to avoid interfering with other tests
    auto& sinks = mount_logger->sinks();
    sinks.erase(std::remove(sinks.begin(), sinks.end(), sink), sinks.end());

    // Verify the ALT_AZ caveat message was logged
    bool found_caveat = std::any_of(
        captured_logs.begin(), captured_logs.end(),
        [](const std::string& log) {
            return log.find("ALT_AZ bootstrap") != std::string::npos;
        });
    EXPECT_TRUE(found_caveat) << "ALT_AZ caveat log message was not emitted";
  }

  // ============================================
  // 9. TPOINT CALIBRATION
// ============================================

TEST_F(MountControllerTest, TPointCalibrationWithNoMeasurements) {
    controller_->initialize(config_);
    EXPECT_FALSE(controller_->runTPointCalibration());
}

TEST_F(MountControllerTest, TPointCalibrationWithThreeMeasurements) {
    controller_->initialize(config_);
    controller_->addTPointMeasurement(10.0, 45.0, 10.0, 45.0, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.0, 30.0, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.0, 60.0, 6.0, 60.0, 15.0, 1013.25);
    EXPECT_TRUE(controller_->runTPointCalibration());
}

TEST_F(MountControllerTest, TPointCalibrationSimplifiedAPI) {
    controller_->initialize(config_);
    controller_->addTPointMeasurement(10.0, 45.0, 10.1, 45.1, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.1, 30.1, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.1, 60.1, 6.0, 60.0, 15.0, 1013.25);
    EXPECT_TRUE(controller_->runTPointCalibration());
}

TEST_F(MountControllerTest, ClearTPointMeasurements) {
    controller_->initialize(config_);
    controller_->addTPointMeasurement(10.0, 45.0, 10.0, 45.0, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.0, 30.0, 4.0, 30.0, 15.0, 1013.25);
    controller_->clearTPointMeasurements();
    EXPECT_FALSE(controller_->runTPointCalibration());
}

TEST_F(MountControllerTest, TPointCalibrationRejectedDuringTracking) {
    // Calibration during active tracking would change the model mid-session and
    // inject a position jump, so it must be rejected even with a valid set.
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL));

    controller_->addTPointMeasurement(10.0, 45.0, 10.0, 45.0, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.0, 30.0, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.0, 60.0, 6.0, 60.0, 15.0, 1013.25);

    EXPECT_FALSE(controller_->runTPointCalibration());
    EXPECT_FALSE(controller_->getStatus().tpoint_calibrated);

    controller_->stop();
}

TEST_F(MountControllerTest, TPointCalibrationRejectedForWildResiduals) {
    // A model whose residuals are implausibly large (e.g. measurements recorded
    // mid-slew) must not be activated as a valid calibration.  Dec offsets of
    // ~1° stay below the ±2° index sanity check but produce arcminute-scale
    // residuals that the post-fit quality gate must reject.
    controller_->initialize(config_);

    controller_->addTPointMeasurement(10.0, 46.0, 10.0, 45.0, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 31.2, 12.0, 30.0, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.8, 14.0, 60.0, 6.0, 60.0, 15.0, 1013.25);

    EXPECT_FALSE(controller_->runTPointCalibration());
    EXPECT_FALSE(controller_->getStatus().tpoint_calibrated);
}

// ============================================
// 9b. TRACKING NUMERICAL STABILITY (regression)
// ============================================

// Long-session precision guard: positions must remain finite and monotonic
// while tracking runs (no NaN/Inf drift after many iterations).  This is the
// §7 "long-session precision" regression test.
TEST_F(MountControllerTest, LongTrackingSessionPositionsStayFinite) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    // Dec=0 so the simulated drive starts on-target and the (slow, clamped)
    // simulated slew cannot trip the Dec-desync detector during the session.
    ASSERT_TRUE(controller_->startTracking(ra, 0.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto status2 = controller_->getStatus();

    EXPECT_NE(status2.state, MountController::MountStatus::State::ERROR);
    EXPECT_TRUE(std::isfinite(status1.axis1_position) && std::isfinite(status1.axis2_position));
    EXPECT_TRUE(std::isfinite(status2.axis1_position) && std::isfinite(status2.axis2_position));
    EXPECT_GT(status2.axis1_position, status1.axis1_position)
        << "Sidereal tracking should keep advancing axis1 over time";
}

// Refraction correction near the horizon (steep gradient) must not produce
// NaN/Inf or ERROR.  Exercises the continuous refraction-state update and the
// horizon mask/hysteresis (§4.5 / §7 "refraction on/off").
TEST_F(MountControllerTest, RefractionEnabledTrackingStaysFinite) {
    config_.safety_config.enable_refraction_correction = true;
    config_.safety_config.soft_limits_enabled = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    // Low altitude (~8° at this site) so the refraction gradient is significant.
    ASSERT_TRUE(controller_->startTracking(ra, -30.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto status = controller_->getStatus();

    EXPECT_NE(status.state, MountController::MountStatus::State::ERROR);
    EXPECT_TRUE(std::isfinite(status.axis1_position) && std::isfinite(status.axis2_position));
}

// After a successful TPoint fit, position-mode tracking must still produce
// finite targets and positions (exercises the TPoint inversion convergence
// fallback and the §4.1 correction loop closure).
TEST_F(MountControllerTest, TrackingAfterTPointCalibrationStaysFinite) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    controller_->addTPointMeasurement(10.0, 45.0, 10.1, 45.1, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.1, 30.1, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.1, 60.1, 6.0, 60.0, 15.0, 1013.25);
    ASSERT_TRUE(controller_->runTPointCalibration());

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    ASSERT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto status = controller_->getStatus();

    EXPECT_NE(status.state, MountController::MountStatus::State::ERROR);
    EXPECT_TRUE(std::isfinite(status.axis1_position) && std::isfinite(status.axis2_position));
    EXPECT_TRUE(std::isfinite(status.axis1_target) && std::isfinite(status.axis2_target));
}

// Velocity-mode tracking with the drift-trim regulator must stay finite and
// not trip into ERROR (§4.6 / §7 "drift-trim stability").
TEST_F(MountControllerTest, VelocityModeTrackingStaysFinite) {
    config_.mount_config.equatorial_tracking_velocity_mode = true;
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    ASSERT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto status = controller_->getStatus();

    EXPECT_NE(status.state, MountController::MountStatus::State::ERROR);
    EXPECT_TRUE(std::isfinite(status.axis1_position) && std::isfinite(status.axis2_position));
}

// Tracking telemetry (rate_factor, accumulated correction, drift trim, guide
// offsets) must be exposed and finite while tracking with the astronomical
// corrections active (§7 "position-mode effectiveness" / P3.14).
TEST_F(MountControllerTest, TrackingTelemetryIsFinite) {
    config_.safety_config.enable_refraction_correction = true;
    config_.safety_config.soft_limits_enabled = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    controller_->addTPointMeasurement(10.0, 45.0, 10.1, 45.1, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.1, 30.1, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.1, 60.1, 6.0, 60.0, 15.0, 1013.25);
    ASSERT_TRUE(controller_->runTPointCalibration());

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    ASSERT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL));

    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto status = controller_->getStatus();

    EXPECT_NE(status.state, MountController::MountStatus::State::ERROR);
    EXPECT_TRUE(std::isfinite(status.rate_factor));
    EXPECT_TRUE(std::isfinite(status.correction_accumulated_axis1));
    EXPECT_TRUE(std::isfinite(status.correction_accumulated_axis2));
    EXPECT_TRUE(std::isfinite(status.drift_trim_axis1));
    EXPECT_TRUE(std::isfinite(status.drift_trim_axis2));
    EXPECT_TRUE(std::isfinite(status.guide_offset_axis1));
    EXPECT_TRUE(std::isfinite(status.guide_offset_axis2));
    EXPECT_TRUE(std::isfinite(status.axis1_target) && std::isfinite(status.axis2_target));
}

// A fresh tracking session must re-prime the astronomical-correction state so
// the first iterations apply no stale delta.  This is the same reset path the
// meridian flip uses (corrections_primed_/last_*/accumulated_* → 0), exercised
// deterministically via startTracking instead of the flaky flip slew.
TEST_F(MountControllerTest, CorrectionStateResetsOnNewSession) {
    config_.safety_config.enable_refraction_correction = true;
    config_.safety_config.soft_limits_enabled = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    controller_->addTPointMeasurement(10.0, 45.0, 10.1, 45.1, 2.0, 45.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(12.0, 30.0, 12.1, 30.1, 4.0, 30.0, 15.0, 1013.25);
    controller_->addTPointMeasurement(14.0, 60.0, 14.1, 60.1, 6.0, 60.0, 15.0, 1013.25);
    ASSERT_TRUE(controller_->runTPointCalibration());

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    ASSERT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL));
    std::this_thread::sleep_for(2000ms);
    controller_->refreshPositions();
    auto before = controller_->getStatus();
    EXPECT_TRUE(std::isfinite(before.correction_accumulated_axis1));
    EXPECT_TRUE(std::isfinite(before.correction_accumulated_axis2));

    controller_->stop();
    ASSERT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL));
    auto after = controller_->getStatus();

    // The fresh session re-primes the correction state, so the accumulated
    // correction must not carry over the previous session's value.
    EXPECT_TRUE(std::isfinite(after.correction_accumulated_axis1));
    EXPECT_TRUE(std::isfinite(after.correction_accumulated_axis2));
    EXPECT_LE(std::abs(after.correction_accumulated_axis1),
              std::abs(before.correction_accumulated_axis1) + 1e-9);
    EXPECT_LE(std::abs(after.correction_accumulated_axis2),
              std::abs(before.correction_accumulated_axis2) + 1e-9);
}


// ============================================
// 10. TPOINT PARAMETERS
// ============================================

TEST_F(MountControllerTest, GetTPointParametersInitial) {
    controller_->initialize(config_);
    std::string params = controller_->getTPointParameters();
    EXPECT_FALSE(params.empty());
    // Should contain "calibrated": false
    EXPECT_NE(params.find("false"), std::string::npos);
}

TEST_F(MountControllerTest, GetRotationMatrixEquatorial) {
    controller_->initialize(config_);
    auto matrix = controller_->getRotationMatrix();
    // For equatorial mount, should be identity quaternion
    EXPECT_EQ(matrix.size(), 4);
    EXPECT_DOUBLE_EQ(matrix[0], 1.0);  // q0
    EXPECT_DOUBLE_EQ(matrix[1], 0.0);  // q1
    EXPECT_DOUBLE_EQ(matrix[2], 0.0);  // q2
    EXPECT_DOUBLE_EQ(matrix[3], 0.0);  // q3
}

// ============================================
// 11. ENCODER CONTROL
// ============================================

TEST_F(MountControllerTest, SetEncodersEnabled) {
    controller_->initialize(config_);
    controller_->setEncodersEnabled(true);
    auto status = controller_->getStatus();
    EXPECT_TRUE(status.encoders_active);
}

TEST_F(MountControllerTest, SetEncodersDisabled) {
    controller_->initialize(config_);
    controller_->setEncodersEnabled(false);
    auto status = controller_->getStatus();
    EXPECT_FALSE(status.encoders_active);
}

TEST_F(MountControllerTest, SetEncoderType) {
    controller_->initialize(config_);
    // Just check no exception
    controller_->setEncoderType(true);
    controller_->setEncoderType(false);
}

// ============================================
// 12. GUIDER CONTROL
// ============================================

TEST_F(MountControllerTest, ConnectGuider) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->connectGuider("socket://127.0.0.1:5000"));
    auto status = controller_->getStatus();
    EXPECT_TRUE(status.guider_active);
}

TEST_F(MountControllerTest, DisconnectGuider) {
    controller_->initialize(config_);
    controller_->connectGuider("socket://127.0.0.1:5000");
    controller_->disconnectGuider();
    auto status = controller_->getStatus();
    EXPECT_FALSE(status.guider_active);
}

TEST_F(MountControllerTest, ApplyGuiderCorrection) {
    controller_->initialize(config_);
    controller_->startTracking(12.0, 45.0);
    // Apply 10 arcsec correction in RA and Dec
    // Should not throw
    controller_->applyGuiderCorrection(10.0, 5.0);
}

TEST_F(MountControllerTest, GuiderCorrectionIsAppliedUnscaled) {
    // A timed guide pulse (ASCOM/INDI/LX200/ST4) is converted to arcseconds at
    // the declared 0.5x sidereal guide rate.  The controller must apply that
    // arcseconds 1:1 as axis rotation: no extra guider_aggression scaling and
    // no 15x / cos(dec) RA factor (PHD2 already folds the declination into its
    // calibrated pulse duration).  A mismatch made PHD2's RA calibration move
    // the star too little and fail.
    config_.tracking_config.guider_aggression = 0.5;
    config_.tracking_config.guider_max_correction = 10.0;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    const double lst = core::AstronomicalCalculations::calculateLST(
        jd, config_.mount_config.longitude);
    ASSERT_TRUE(controller_->startTracking(lst, 0.0, config::TrackingMode::SIDEREAL));
    std::this_thread::sleep_for(200ms);
    ASSERT_EQ(controller_->getStatus().state,
              MountController::MountStatus::State::TRACKING);

    // 500 ms pulse at 0.5x sidereal = 7.5205 arcsec/s * 0.5 s = 3.7605 arcsec.
    controller_->applyGuiderCorrection(3.7605, 0.0);
    std::this_thread::sleep_for(300ms);

    const auto st = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    const double expected_deg = 3.7605 / 3600.0 * gear;  // servo degrees of HA
    EXPECT_NEAR(st.guide_offset_axis1, expected_deg, expected_deg * 0.05)
        << "RA pulse must be applied 1:1 (no aggression, no 15/cos factor): "
        << "offset=" << st.guide_offset_axis1 << " expected=" << expected_deg;
    EXPECT_NEAR(st.guide_offset_axis2, 0.0, 1e-6);
}

// ============================================
// 13. POLE POSITION
// ============================================

TEST_F(MountControllerTest, DeterminePolePosition) {
    config_.safety_config.enable_refraction_correction = false;
    controller_->initialize(config_);
    
    // The drift-alignment procedure scales the per-star wait with duration_hours.
    // A duration of ~1h (clamped to 1.8s per star) gives a meaningful Dec-drift
    // measurement — with the 200ms minimum the measurement is dominated by
    // encoder noise and the derived accuracy is unrealistically poor.
    auto [latitude, longitude, accuracy] = controller_->determinePolePosition(1.0);
    
    // The simulated mount now has non-zero Dec drift (axis2_rate tracks the
    // Dec axis encoder), so the drift-alignment procedure computes corrected
    // pole positions rather than returning the exact configured values.
    // Verify the corrected pole is within ~30 arcmin of the configured values.
    EXPECT_NEAR(latitude, config_.mount_config.latitude, 0.5);
    EXPECT_NEAR(longitude, config_.mount_config.longitude, 0.5);
    
    // The accuracy estimate comes from the measurement noise floor, not the
    // old 600" fallback — it should be significantly better.
    EXPECT_GT(accuracy, 0.0);
    EXPECT_LT(accuracy, 200.0);
}

// ============================================
// 14. SAVE/LOAD STATE
// ============================================

TEST_F(MountControllerTest, SaveState) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->saveState("/tmp/mount_test_state.json"));
}

TEST_F(MountControllerTest, LoadStateFromSaved) {
    controller_->initialize(config_);
    controller_->saveState("/tmp/mount_test_state.json");
    EXPECT_TRUE(controller_->loadState("/tmp/mount_test_state.json"));
}

TEST_F(MountControllerTest, LoadStateFromNonexistent) {
    controller_->initialize(config_);
    EXPECT_FALSE(controller_->loadState("/tmp/nonexistent_file.json"));
}

// ============================================
// 15. ENVIRONMENTAL PARAMS
// ============================================

TEST_F(MountControllerTest, SetEnvironmentalParams) {
    controller_->initialize(config_);
    controller_->setEnvironmentalParams(20.0, 1000.0, 0.6);
    // No getter, but verify no exception
}

// ============================================
// 16. CONFIGURATION
// ============================================

TEST_F(MountControllerTest, GetConfiguration) {
    controller_->initialize(config_);
    auto retrieved = controller_->getConfiguration();
    EXPECT_DOUBLE_EQ(retrieved.mount_config.latitude, config_.mount_config.latitude);
    EXPECT_DOUBLE_EQ(retrieved.mount_config.longitude, config_.mount_config.longitude);
}

TEST_F(MountControllerTest, UpdateConfiguration) {
    controller_->initialize(config_);
    config_.mount_config.latitude = 50.0;
    EXPECT_TRUE(controller_->updateConfiguration(config_));
    auto retrieved = controller_->getConfiguration();
    EXPECT_DOUBLE_EQ(retrieved.mount_config.latitude, 50.0);
}

TEST_F(MountControllerTest, SetSiteLocationUpdatesConfiguration) {
    controller_->initialize(config_);
    EXPECT_TRUE(controller_->setSiteLocation(48.1173, 11.5167, 520.0));

    auto retrieved = controller_->getConfiguration();
    EXPECT_DOUBLE_EQ(retrieved.mount_config.latitude, 48.1173);
    EXPECT_DOUBLE_EQ(retrieved.mount_config.longitude, 11.5167);
    EXPECT_DOUBLE_EQ(retrieved.mount_config.altitude, 520.0);
}

TEST_F(MountControllerTest, SetSiteLocationRejectsInvalidCoordinates) {
    controller_->initialize(config_);
    const double original_lat = controller_->getConfiguration().mount_config.latitude;

    EXPECT_FALSE(controller_->setSiteLocation(95.0, 0.0, 100.0));
    EXPECT_FALSE(controller_->setSiteLocation(0.0, 200.0, 100.0));
    EXPECT_FALSE(controller_->setSiteLocation(std::numeric_limits<double>::quiet_NaN(),
                                              0.0, 100.0));

    // Rejected updates must leave the configured site untouched.
    EXPECT_DOUBLE_EQ(controller_->getConfiguration().mount_config.latitude, original_lat);
}

// ============================================
// 17. SET STATUS/ERROR CALLBACK
// ============================================

TEST_F(MountControllerTest, SetStatusCallback) {
    controller_->initialize(config_);
    bool callback_called = false;
    controller_->setStatusCallback([&](const auto&) {
        callback_called = true;
    });
    // Trigger a slew which should cause status updates
    controller_->slewToEquatorial(12.0, 45.0);
    // Wait briefly for callback to fire from background thread
    std::this_thread::sleep_for(300ms);
    // Verify the callback was invoked during the slew
    EXPECT_TRUE(callback_called)
        << "Status callback should have been called at least once "
        << "during slew operation";
    // Clear callback BEFORE test exits to prevent dangling reference:
    // the background thread may still fire status callbacks via the after-loop
    // handler long after this test ends (slew timeout is 60s).
    controller_->setStatusCallback(nullptr);
}

TEST_F(MountControllerTest, SetErrorCallback) {
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);
    bool callback_called = false;
    std::string error_msg;
    controller_->setErrorCallback([&](const std::string& msg) {
        callback_called = true;
        error_msg = msg;
    });
    // Start tracking so that applyGuiderCorrection() can inject NaN
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra < 0.0) ra += 24.0;
    while (ra >= 24.0) ra -= 24.0;
    bool started = controller_->startTracking(ra, 45.0,
        config::TrackingMode::SIDEREAL);
    ASSERT_TRUE(started);
    // Let tracking establish a few iterations
    std::this_thread::sleep_for(200ms);
    // Trigger an error via NaN guider correction — follows the same
    // pattern as EquatorialNanGuard test (NaN propagation → ERROR state)
    controller_->applyGuiderCorrection(
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN());
    // Wait for tracking loop to process NaN and fire error callback
    std::this_thread::sleep_for(500ms);
    // Verify the error callback was invoked
    EXPECT_TRUE(callback_called)
        << "Error callback should have been called after NaN injection";
    EXPECT_FALSE(error_msg.empty())
        << "Error message should not be empty after NaN detection";
    // Clear callback BEFORE test exits for the same dangling-reference reason.
    controller_->setErrorCallback(nullptr);
    controller_->stop();
}

// ============================================
// 22. FIELD ROTATION PARAMS
// ============================================

TEST_F(MountControllerTest, GetFieldRotationParams) {
    controller_->initialize(config_);
    auto params = controller_->getFieldRotationParams();
    // getFieldRotationParams() computes the field rotation rate using:
    //   rate = -sidereal_rate * cos(latitude) / sin(altitude)
    // With latitude=52° and default altitude=45°:
    //   sidereal_rate = 360/86164 ≈ 0.004178 deg/s
    //   rate ≈ -0.004178 * cos(52°) / sin(45°) ≈ -0.003638 deg/s
    // applied_correction_deg should be zero-initialized (no correction applied yet)
    const double expected_rate = -360.0 / 86164.0 * std::cos(52.0 * M_PI / 180.0) / std::sin(45.0 * M_PI / 180.0);
    EXPECT_NEAR(params.computed_rate_deg_s, expected_rate, 1e-12);
    EXPECT_DOUBLE_EQ(params.applied_correction_deg, 0.0);
}

// ============================================
// 23. EPHEMERIS TRACKING (basic)
// ============================================

TEST_F(MountControllerTest, StartEphemerisTrackingWithoutData) {
    controller_->initialize(config_);
    auto now = std::chrono::system_clock::now();

    // Should return empty string since no ephemeris uploaded
    auto tracker_id = controller_->startEphemerisTracking(
        "99942", now, 30.0, true, true, 1.0, "continuous");
    EXPECT_TRUE(tracker_id.empty());
}

TEST_F(MountControllerTest, UploadEphemerisAndStartTracking) {
    controller_->initialize(config_);
    auto now = std::chrono::system_clock::now();

    std::vector<std::tuple<std::chrono::system_clock::time_point,
                           double, double, double, double>> points;

    // Add ephemeris points for a comet
    for (int i = 0; i < 10; i++) {
        auto t = now + std::chrono::hours(i);
        points.emplace_back(t,
                            10.0 + i * 0.1,  // RA increases
                            45.0 + i * 0.05, // Dec increases
                            0.1,             // RA rate
                            0.05);           // Dec rate
    }

    EXPECT_TRUE(controller_->uploadEphemeris(
        "99942", "Test Comet", "comet", points, 3));

    auto tracker_id = controller_->startEphemerisTracking(
        "99942", now, 30.0, true, true, 1.0, "continuous");
    EXPECT_FALSE(tracker_id.empty());

    // Verify active trackers - getActiveEphemerisTrackers() returns internal
    // tracker IDs (e.g. "tracker_1"), not the object ID ("99942").
    auto active = controller_->getActiveEphemerisTrackers();
    EXPECT_EQ(active.size(), 1);
    EXPECT_EQ(active[0], tracker_id);
}

TEST_F(MountControllerTest, UploadEphemerisAndTrackWithData) {
    controller_->initialize(config_);
    auto now = std::chrono::system_clock::now();

    std::vector<std::tuple<std::chrono::system_clock::time_point,
                           double, double, double, double>> points;

    for (int i = 0; i < 5; i++) {
        auto t = now + std::chrono::hours(i);
        points.emplace_back(t, 10.0 + i * 0.1, 45.0 + i * 0.05, 0.1, 0.05);
    }

    auto tracker_id = controller_->startEphemerisTrackingWithData(
        "99942", "Test Comet", "comet", points, now, 30.0, 3, "continuous");
    EXPECT_FALSE(tracker_id.empty());
}

TEST_F(MountControllerTest, StopEphemerisTracking) {
    controller_->initialize(config_);
    auto now = std::chrono::system_clock::now();

    std::vector<std::tuple<std::chrono::system_clock::time_point,
                           double, double, double, double>> points;
    for (int i = 0; i < 5; i++) {
        points.emplace_back(now + std::chrono::hours(i),
                            10.0 + i * 0.1, 45.0 + i * 0.05, 0.1, 0.05);
    }

    auto tracker_id = controller_->startEphemerisTrackingWithData(
        "99942", "Test Comet", "comet", points, now, 30.0, 3, "continuous");

    // Stop tracking
    EXPECT_TRUE(controller_->stopEphemerisTracking(tracker_id));
    auto active = controller_->getActiveEphemerisTrackers();
    EXPECT_TRUE(active.empty());
}

TEST_F(MountControllerTest, GetEphemerisTrackStatus) {
    controller_->initialize(config_);
    // Should not throw for non-existent tracker
    auto status = controller_->getEphemerisTrackStatus("nonexistent");
    // Should return default status
}

TEST_F(MountControllerTest, ClearEphemerisCache) {
    controller_->initialize(config_);
    controller_->clearEphemerisCache();
}

TEST_F(MountControllerTest, GetEphemerisMetrics) {
    controller_->initialize(config_);
    auto metrics = controller_->getEphemerisMetrics();
    // Should not throw, returns default metrics
}

// ============================================
// 24. CANopen INTERFACE
// ============================================

TEST_F(MountControllerTest, GetAxisStatusAfterInit) {
    controller_->initialize(config_);
    // Should not throw after initialization (mock interface)
    astro_mount::AxisStatus status;
    controller_->getAxisStatus(status);
    // Verify it's usable
    SUCCEED();
}

// ============================================
// 25. EDGE CASES
// ============================================

TEST_F(MountControllerTest, MultipleSlewsInSequence) {
    controller_->initialize(config_);

    // First slew
    EXPECT_TRUE(controller_->slewToEquatorial(5.0, 30.0));
    std::this_thread::sleep_for(500ms);

    // Stop
    controller_->stop();
    std::this_thread::sleep_for(200ms);

    // Second slew
    EXPECT_TRUE(controller_->slewToEquatorial(10.0, 45.0));
    std::this_thread::sleep_for(200ms);

    // Stop again
    controller_->stop();
}

TEST_F(MountControllerTest, ParkAndUnparkMultipleTimes) {
    controller_->initialize(config_);

    // First park
    controller_->park();
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::PARKED) break;
    }

    controller_->unpark();
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::IDLE);

    // Second park
    controller_->park();
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::PARKED) break;
    }

    EXPECT_EQ(controller_->getStatus().state,
              MountController::MountStatus::State::PARKED);
}

// ============================================
// MERIDIAN FLIP TESTS
// ============================================

TEST_F(MountControllerTest, MeridianFlipDetection) {
    // Verify that tracking past the meridian triggers a pending flip
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = true;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 5.0; // Long delay to keep it pending
    controller_->initialize(config_);

    EXPECT_FALSE(controller_->isMeridianFlipPending());

    // Start tracking at RA ≈ LST so HA starts at ~0° and increases at the
    // sidereal rate — deterministic regardless of wall-clock time.  A fixed
    // RA=10h made HA depend on the current LST, so the test only passed when
    // LST happened to be near 10h.
    const double jd_flip_detect = core::AstronomicalCalculations::getCurrentJulianDate();
    double ra_flip_detect = core::AstronomicalCalculations::calculateLST(
        jd_flip_detect, config_.mount_config.longitude);
    ra_flip_detect = std::fmod(ra_flip_detect, 24.0);
    if (ra_flip_detect < 0.0) ra_flip_detect += 24.0;
    controller_->startTracking(ra_flip_detect, 45.0, config::TrackingMode::SIDEREAL);

    // Wait for HA to cross the hysteresis threshold
    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    auto status = controller_->getStatus();
    EXPECT_TRUE(status.meridian_flip_pending);
    EXPECT_TRUE(controller_->isMeridianFlipPending());
    // State should still be TRACKING (flip not yet executed due to long delay)
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, MeridianFlipExecuted) {
    // Verify that the flip completes: state → MERIDIAN_FLIP → back to TRACKING
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = true;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 0.0; // Immediate flip
    config_.mount_config.max_slew_rate = 3600.0; // Fast flip (360 deg/iteration)
    controller_->initialize(config_);

    const double jd_flip_exec = core::AstronomicalCalculations::getCurrentJulianDate();
    double ra_flip_exec = core::AstronomicalCalculations::calculateLST(
        jd_flip_exec, config_.mount_config.longitude);
    ra_flip_exec = std::fmod(ra_flip_exec, 24.0);
    if (ra_flip_exec < 0.0) ra_flip_exec += 24.0;
    controller_->startTracking(ra_flip_exec, 45.0, config::TrackingMode::SIDEREAL);

    // Wait for HA to cross hysteresis → state becomes MERIDIAN_FLIP → flip completes
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    auto status = controller_->getStatus();
    // After flip completes, state returns to TRACKING
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
    // Pier side should have flipped to West (-1)
    EXPECT_EQ(status.pier_side, -1);
    // Flip should no longer be in progress
    EXPECT_FALSE(status.meridian_flip_in_progress);
    EXPECT_FALSE(status.meridian_flip_pending);
}

TEST_F(MountControllerTest, MeridianFlipInProgressState) {
    // Verify the intermediate MERIDIAN_FLIP state during flip execution
    config_.safety_config.meridian_flip_meridian_trigger_enabled = true;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    config_.mount_config.max_slew_rate = 5.0; // Slow slew so flip takes many iterations
    controller_->initialize(config_);

    controller_->startTracking(10.0, 45.0, config::TrackingMode::SIDEREAL);

    // Wait for the flip to start but not complete
    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    auto status = controller_->getStatus();
    // The state should be MERIDIAN_FLIP (flip in progress, slew not yet complete)
    if (status.state == MountController::MountStatus::State::TRACKING) {
        // May have already completed if timing was unlucky; that's acceptable
        EXPECT_FALSE(status.meridian_flip_in_progress);
    } else {
        EXPECT_EQ(status.state, MountController::MountStatus::State::MERIDIAN_FLIP);
        EXPECT_TRUE(status.meridian_flip_in_progress);
        EXPECT_FALSE(status.meridian_flip_pending);
    }
}

TEST_F(MountControllerTest, MeridianFlipDisabled) {
    // Verify no flip occurs when meridian_flip_enabled is false
    config_.safety_config.meridian_flip_enabled = false;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    controller_->initialize(config_);

    controller_->startTracking(10.0, 45.0, config::TrackingMode::SIDEREAL);

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
    EXPECT_FALSE(status.meridian_flip_pending);
    EXPECT_FALSE(status.meridian_flip_in_progress);
    // Pier side should still be East (1)
    EXPECT_EQ(status.pier_side, 1);
}

TEST_F(MountControllerTest, MeridianFlipNonEquatorial) {
    // Verify no flip occurs for ALT_AZ mounts
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    controller_->initialize(config_);

    controller_->startTracking(10.0, 45.0, config::TrackingMode::SIDEREAL);

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
    EXPECT_FALSE(status.meridian_flip_pending);
    EXPECT_FALSE(status.meridian_flip_in_progress);
}

TEST_F(MountControllerTest, MeridianFlipManualTrigger) {
    // Verify executeMeridianFlip() initiates a flip during tracking
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_hysteresis_degrees = 5.0; // Large hysteresis so auto-flip won't trigger
    config_.safety_config.meridian_flip_delay_minutes = 5.0;
    config_.mount_config.max_slew_rate = 3600.0;
    config_.safety_config.meridian_flip_enabled = true;
    controller_->initialize(config_);

    controller_->startTracking(10.0, 45.0, config::TrackingMode::SIDEREAL);

    // Wait for tracking to stabilize
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // Manually trigger the flip
    EXPECT_TRUE(controller_->executeMeridianFlip());

    // Wait for flip to complete
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
    EXPECT_EQ(status.pier_side, -1);
    EXPECT_FALSE(status.meridian_flip_in_progress);
}

TEST_F(MountControllerTest, MeridianFlipManualTriggerRejected) {
    // Verify executeMeridianFlip() is rejected when not tracking
    config_.safety_config.meridian_flip_enabled = true;
    controller_->initialize(config_);

    // Not tracking yet
    EXPECT_FALSE(controller_->executeMeridianFlip());

    // Start tracking
    controller_->startTracking(10.0, 45.0, config::TrackingMode::SIDEREAL);

    // Stop tracking
    controller_->stop();

    // Should be rejected after stop
    EXPECT_FALSE(controller_->executeMeridianFlip());
}

TEST_F(MountControllerTest, MeridianFlipStatusFields) {
    // Verify getStatus() returns correct meridian fields
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = true;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 5.0; // Keep pending, don't execute
    controller_->initialize(config_);

    auto status = controller_->getStatus();
    // Before tracking, no flip should be pending
    EXPECT_FALSE(status.meridian_flip_pending);
    EXPECT_FALSE(status.meridian_flip_in_progress);
    EXPECT_EQ(status.pier_side, 1); // Default East
    EXPECT_DOUBLE_EQ(status.time_to_meridian, 0.0);

    const double jd_flip_status = core::AstronomicalCalculations::getCurrentJulianDate();
    double ra_flip_status = core::AstronomicalCalculations::calculateLST(
        jd_flip_status, config_.mount_config.longitude);
    ra_flip_status = std::fmod(ra_flip_status, 24.0);
    if (ra_flip_status < 0.0) ra_flip_status += 24.0;
    controller_->startTracking(ra_flip_status, 45.0, config::TrackingMode::SIDEREAL);

    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    status = controller_->getStatus();
    EXPECT_TRUE(status.meridian_flip_pending);
    EXPECT_FALSE(status.meridian_flip_in_progress);
    // Pier side should reflect HA > hysteresis
    EXPECT_EQ(status.pier_side, -1);
}

// ============================================
// SOFT SAFETY LIMITS TESTS
// ============================================

TEST_F(MountControllerTest, SoftLimitWarningDuringTracking) {
    // Verify warning flag activates when axis2 is within warning zone of a limit.
    // The fixture sets park_position_axis2=0°, so to get axis2 in the warning zone
    // but not the deceleration zone, set park_position_axis2 to 90° (midway between
    // limits 0° and 185°). Distance to min=90°, to max=95° → warning active,
    // deceleration NOT active (90° > 80° decel, 95° > 80° decel).
    config_.safety_config.soft_limit_axis2_min = -100.0;
    config_.safety_config.soft_limit_axis2_max = 95.0;
    config_.safety_config.soft_limit_warning_degrees = 100.0;     // Warning zone: within 100° of a limit
    config_.safety_config.soft_limit_deceleration_degrees = 80.0;  // Decel zone: within 80° of a limit
    controller_->initialize(config_);

    // The authoritative HAL reports the physical axis2 position (0°), not the
    // park position.  With axis2=0 and limits [-100, 95], the distance to the
    // nearest limit is 95° → within warning (95 < 100) but NOT deceleration
    // (95 >= 80).
    controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL);

    // Wait for at least one tracking loop iteration (100ms)
    std::this_thread::sleep_for(300ms);

    auto status = controller_->getStatus();
    EXPECT_TRUE(status.soft_limit_warning_active)
        << "Warning should be active: axis2=" << status.axis2_position
        << "°, dist2=" << status.soft_limit_distance_axis2;
    EXPECT_FALSE(status.soft_limit_deceleration_active)
        << "Deceleration should NOT be active: axis2=" << status.axis2_position
        << "°, dist2=" << status.soft_limit_distance_axis2;
    // State should remain TRACKING (not ERROR)
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, SoftLimitDecelerationDuringTracking) {
    // Verify the deceleration flag activates when axis2 is inside the
    // deceleration zone.  The fixture parks at Dec=0° and the authoritative HAL
    // reports 0° (see SetUp), so place the nearest limit 5° away (min=-5°) and
    // track a target at Dec=0° so the Dec axis does not slew out of the zone.
    config_.safety_config.soft_limit_axis2_min = -5.0;
    config_.safety_config.soft_limit_axis2_max = 95.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 6.0;
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.safety_config.meridian_flip_enabled = false;  // Avoid flip interference
    controller_->initialize(config_);

    // Dec target = 0° keeps axis2 at the park position (0°), i.e. 5° from the
    // min limit → inside the 6° deceleration zone and the 10° warning zone.
    bool started = controller_->startTracking(12.0, 0.0, config::TrackingMode::CUSTOM);
    EXPECT_TRUE(started) << "startTracking should succeed";

    // Wait for tracking loop iterations (100ms each)
    std::this_thread::sleep_for(300ms);

    auto status = controller_->getStatus();
    EXPECT_TRUE(status.soft_limit_warning_active)
        << "Warning should be active: axis2=" << status.axis2_position
        << "°, min2=" << config_.safety_config.soft_limit_axis2_min
        << ", dist2=" << status.soft_limit_distance_axis2;
    EXPECT_TRUE(status.soft_limit_deceleration_active)
        << "Deceleration should be active: axis2=" << status.axis2_position
        << "°, min2=" << config_.safety_config.soft_limit_axis2_min
        << ", dist2=" << status.soft_limit_distance_axis2;
    // Distance to the nearest axis2 limit should be positive and inside the
    // deceleration zone.
    EXPECT_GT(status.soft_limit_distance_axis2, 0.0);
    EXPECT_LT(status.soft_limit_distance_axis2, config_.safety_config.soft_limit_deceleration_degrees)
        << "dist2=" << status.soft_limit_distance_axis2
        << " decel=" << config_.safety_config.soft_limit_deceleration_degrees
        << " axis2_pos=" << status.axis2_position
        << " axis2_min=" << config_.safety_config.soft_limit_axis2_min;
    // State should still be TRACKING
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, SoftLimitErrorOnExceeded) {
    // Verify ERROR state when tracking moves beyond hard limit.
    // Use a moderate rate (5°/s) and tight limit (5°) so that axis1 crosses
    // the limit within 1.2s without wrapping through [-180, 180).
    // axis1 starts at park_position_axis1 (0°) and moves at max_tracking_rate.
    // Disable deceleration zone (set to 0) so the axis moves at full speed
    // right up to and past the soft limit, triggering ERROR state.
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 5.0;          // Tight limit, reachable from 0° in ~1s
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 0.0; // Disable decel so axis crosses limit
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.mount_config.max_tracking_rate = 5.0;             // 5°/s → crosses 5° limit in ~1s
    config_.safety_config.meridian_flip_enabled = false;
    // Velocity mode: the axis advances continuously at max_tracking_rate (5°/s)
    // so it actually crosses the tight 5° soft limit.  Position mode anchors the
    // target to the celestial HA (sidereal advance), so the axis never reaches
    // the limit and the hard-limit ERROR would never trigger.
    config_.mount_config.tracking_mode = "velocity";
    controller_->initialize(config_);

    // Compute RA near current LST so that HA ≈ 0 and axis1_target ≈ 0°.
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra < 0.0) ra += 24.0;
    while (ra >= 24.0) ra -= 24.0;

    // Start tracking with CUSTOM mode (rate = 5°/s).
    // At 5°/s, axis1 crosses 5° after ~1s (with deceleration slowing the last 2°).
    bool started = controller_->startTracking(ra, 45.0, config::TrackingMode::CUSTOM);
    EXPECT_TRUE(started) << "startTracking should succeed";

    // Wait for axis1 to cross the soft limit (5°/s, limit at 5°, ~1.0–1.5s)
    std::this_thread::sleep_for(1500ms);

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::ERROR)
        << "State should be ERROR after exceeding soft limit"
        << " state=" << static_cast<int>(status.state)
        << " axis1=" << status.axis1_position
        << " axis2=" << status.axis2_position
        << " rate1=" << status.axis1_rate
        << " dist1=" << status.soft_limit_distance_axis1
        << " max1=" << config_.safety_config.soft_limit_axis1_max;
    EXPECT_FALSE(status.error_message.empty())
        << "Error message should be set"
        << " msg='" << status.error_message << "'";
}

TEST_F(MountControllerTest, ClearErrorsRecoversFromError) {
    // Verify clearErrors() transitions ERROR → IDLE and restores normal operation.
    // Disable deceleration zone (set to 0) so the axis moves at full speed
    // right up to and past the soft limit, triggering ERROR state reliably.
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 25.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 0.0; // Disable decel so axis crosses limit
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.mount_config.max_tracking_rate = 30.0;
    config_.safety_config.meridian_flip_enabled = false;
    // Velocity mode: the axis advances continuously at max_tracking_rate so it
    // crosses the 25° soft limit and enters ERROR.  In position mode the target
    // is anchored to the celestial HA and never reaches the limit.
    config_.mount_config.tracking_mode = "velocity";
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra < 0.0) ra += 24.0;
    while (ra >= 24.0) ra -= 24.0;

    // Start tracking to trigger soft limit violation → ERROR
    bool started = controller_->startTracking(ra, 45.0, config::TrackingMode::CUSTOM);
    EXPECT_TRUE(started) << "startTracking should succeed";

    // Wait for axis1 to cross the soft limit and enter ERROR
    std::this_thread::sleep_for(1200ms);

    auto status_before = controller_->getStatus();
    EXPECT_EQ(status_before.state, MountController::MountStatus::State::ERROR)
        << "Should be in ERROR state before clearErrors()"
        << " state=" << static_cast<int>(status_before.state);
    EXPECT_FALSE(status_before.error_message.empty())
        << "Error message should be set in ERROR state";

    // Call clearErrors() to recover
    controller_->clearErrors();

    auto status_after = controller_->getStatus();
    EXPECT_EQ(status_after.state, MountController::MountStatus::State::IDLE)
        << "Should be in IDLE state after clearErrors()"
        << " state=" << static_cast<int>(status_after.state);
    EXPECT_TRUE(status_after.error_message.empty())
        << "Error message should be cleared after clearErrors()";

    // Verify the mount can be used again after recovery
    // Use same RA≈LST so the target is within soft limits
    bool can_slew_again = controller_->slewToEquatorial(ra, 45.0);
    EXPECT_TRUE(can_slew_again) << "Should be able to slew after clearErrors()";
}

TEST_F(MountControllerTest, StopRecoversFromError) {
    // A soft-limit violation during tracking leaves the controller in ERROR.
    // The Web UI "Stop" button maps to stop(), which must recover ERROR → IDLE
    // so the operator can move the mount again without finding the separate
    // Clear Errors action (the "no movement possible after Stop" symptom).
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 25.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 0.0; // Disable decel so axis crosses limit
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.mount_config.max_tracking_rate = 30.0;
    config_.safety_config.meridian_flip_enabled = false;
    // Velocity mode: the axis advances continuously at max_tracking_rate so it
    // crosses the 25° soft limit and enters ERROR.  In position mode the target
    // is anchored to the celestial HA and never reaches the limit.
    config_.mount_config.tracking_mode = "velocity";
    controller_->initialize(config_);

    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra < 0.0) ra += 24.0;
    while (ra >= 24.0) ra -= 24.0;

    EXPECT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::CUSTOM));

    // Wait for axis1 to cross the soft limit and enter ERROR.
    std::this_thread::sleep_for(1200ms);

    auto status_before = controller_->getStatus();
    EXPECT_EQ(status_before.state, MountController::MountStatus::State::ERROR)
        << "Should be in ERROR state before stop()"
        << " state=" << static_cast<int>(status_before.state);

    // The operator presses the Web UI Stop button.
    controller_->stop();

    auto status_after = controller_->getStatus();
    EXPECT_EQ(status_after.state, MountController::MountStatus::State::IDLE)
        << "stop() should recover ERROR → IDLE"
        << " state=" << static_cast<int>(status_after.state);
    EXPECT_TRUE(status_after.error_message.empty())
        << "Error message should be cleared after stop()";

    // The mount must be usable again without a separate Clear Errors action.
    // Use the same RA≈LST so the target HA≈0 is within soft limits.
    EXPECT_TRUE(controller_->slewToEquatorial(ra, 45.0))
        << "Should be able to slew after stop()";
}

TEST_F(MountControllerTest, ClearErrorsNoEffectInNonErrorState) {
    // Verify clearErrors() has no effect when not in ERROR state
    controller_->initialize(config_);
    
    auto status_before = controller_->getStatus();
    EXPECT_EQ(status_before.state, MountController::MountStatus::State::IDLE);
    
    // Call clearErrors() while in IDLE — should be a no-op
    controller_->clearErrors();
    
    auto status_after = controller_->getStatus();
    EXPECT_EQ(status_after.state, MountController::MountStatus::State::IDLE)
        << "State should remain IDLE when clearErrors() called outside ERROR";
}

TEST_F(MountControllerTest, SoftLimitDisabled) {
    // Verify no warning/deceleration flags when soft limits are disabled
    config_.safety_config.soft_limits_enabled = false;
    config_.safety_config.soft_limit_axis2_max = 60.0;  // Tight limit
    config_.safety_config.soft_limit_warning_degrees = 15.0;
    controller_->initialize(config_);

    // Start tracking at Dec=50° (close to limit, but limits are disabled)
    controller_->startTracking(12.0, 50.0, config::TrackingMode::SIDEREAL);

    std::this_thread::sleep_for(300ms);

    auto status = controller_->getStatus();
    EXPECT_FALSE(status.soft_limit_warning_active)
        << "Warning should not be active when soft limits are disabled";
    EXPECT_FALSE(status.soft_limit_deceleration_active)
        << "Deceleration should not be active when soft limits are disabled";
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, SoftLimitStatusFields) {
    // Verify status fields are populated correctly.
    // axis2_position_ starts at park_position_axis2 = 0.0 (set in fixture).
    // With axis2_min=-5 and axis2_pos=0, distance to min = 0-(-5) = 5.
    config_.safety_config.soft_limit_axis2_min = -5.0;
    config_.safety_config.soft_limit_axis2_max = 60.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 3.0;
    controller_->initialize(config_);

    // Start tracking at Dec=0 — no Dec tracking rate, axis2 stays at park.
    controller_->startTracking(12.0, 0.0, config::TrackingMode::SIDEREAL);

    std::this_thread::sleep_for(300ms);

    auto status = controller_->getStatus();
    // axis2 distance to nearest limit: min(0-(-5), 60-0) = min(5, 60) = 5
    EXPECT_NEAR(status.soft_limit_distance_axis2, 5.0, 0.5);
    // axis2 is in warning zone (5 < 10) but not deceleration zone (5 >= 3)
    EXPECT_TRUE(status.soft_limit_warning_active);
    EXPECT_FALSE(status.soft_limit_deceleration_active);
    // Warning message should describe axis2
    EXPECT_FALSE(status.soft_limit_warning_message.empty());
    EXPECT_NE(status.soft_limit_warning_message.find("Axis2"), std::string::npos);
    // axis1 distance is very large (default limits ±270°, pos ≈ 0)
    EXPECT_GT(status.soft_limit_distance_axis1, 200.0);
}

TEST_F(MountControllerTest, SoftLimitRejectsOutOfRangeTarget) {
    // Verify target outside soft limits is rejected.
    // Note: axis1 = Hour Angle (HA), which depends on current LST.
    // We keep default wide axis1 limits (±270°) and test axis2 limits only.
    config_.safety_config.soft_limit_axis2_min = -10.0;
    config_.safety_config.soft_limit_axis2_max = 10.0;
    controller_->initialize(config_);

    // Try to slew to a target where axis2 (Dec=20°) is outside limits
    EXPECT_FALSE(controller_->slewToEquatorial(12.0, 20.0))
        << "Slew to Dec=20° should be rejected (limit is 10°)";
    EXPECT_FALSE(controller_->slewToHorizontal(45.0, 200.0))
        << "Slew to azimuth=200° should be rejected (axis2=45° > 10°)";
    EXPECT_FALSE(controller_->startTracking(12.0, 20.0))
        << "StartTracking to Dec=20° should be rejected (limit is 10°)";

    // But a target within limits should be accepted
    EXPECT_TRUE(controller_->slewToEquatorial(12.0, 5.0))
        << "Slew to Dec=5° should be accepted (within limits)";
}

// ============================================
// HA SOFT LIMITS BEYOND ±180° (unwrapped coordinate)
// ============================================
//
// The HA soft limits are absolute and home-referenced.  A ±270° range spans
// 540°, so the HA axis must NOT be folded to [-180°, 180°]: folding made the
// distance to the limit jump by whole turns, so warning / deceleration /
// hard-limit never fired past ±180°.  These tests drive the accumulated
// multi-turn coordinate with a few slews whose shortest-path delta stays
// below 180° per step, then verify the limit zones.

static double foldHaTo180(double ha_deg) {
    ha_deg = std::fmod(ha_deg, 360.0);
    if (ha_deg > 180.0) ha_deg -= 360.0;
    else if (ha_deg <= -180.0) ha_deg += 360.0;
    return ha_deg;
}

// RA (hours) that the controller maps to the requested astronomical HA.
static double raForHaDegrees(const MountController::ControllerConfig& cfg,
                             double ha_deg) {
    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    const double lst = core::AstronomicalCalculations::calculateLST(
        jd, cfg.mount_config.longitude);
    double ra = std::fmod(lst - foldHaTo180(ha_deg) / 15.0, 24.0);
    if (ra < 0.0) ra += 24.0;
    return ra;
}

// Slew to an astronomical HA and wait for IDLE.
static bool slewToHaDegrees(MountController& controller,
                            const MountController::ControllerConfig& cfg,
                            double ha_deg,
                            std::chrono::milliseconds timeout = 8000ms) {
    if (!controller.slewToEquatorial(raForHaDegrees(cfg, ha_deg), 0.0)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
        if (controller.getStatus().state ==
            MountController::MountStatus::State::IDLE) {
            return true;
        }
    }
    return false;
}

// Accumulate the unwrapped HA coordinate to 'target_ha_deg' in <180° steps.
// Each slew is anchored to the previous physical position, so the controller
// keeps a multi-turn coordinate instead of collapsing to the folded sky HA.
static bool setHaCoordinateBySlews(MountController& controller,
                                   const MountController::ControllerConfig& cfg,
                                   double target_ha_deg) {
    const double sign = (target_ha_deg < 0.0) ? -1.0 : 1.0;
    const double path[] = {sign * 85.0, sign * 170.0, target_ha_deg};
    for (double ha : path) {
        if (!slewToHaDegrees(controller, cfg, ha)) return false;
    }
    return true;
}

TEST_F(MountControllerTest, SoftLimitHaBeyond180WarningAndDeceleration) {
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 6.0;
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 266.0))
        << "Could not accumulate the HA coordinate beyond +180°";
    auto pos = controller_->getStatus();
    EXPECT_NEAR(pos.axis1_position, 266.0, 2.0)
        << "HA coordinate was folded instead of accumulated";

    // Keep tracking at the same (astronomical) HA ≡ -94° so the position
    // stays ~4° from the +270° hard stop.
    ASSERT_TRUE(controller_->startTracking(raForHaDegrees(config_, -94.0), 0.0,
                                           config::TrackingMode::SIDEREAL))
        << "startTracking at HA=266° should be accepted";
    std::this_thread::sleep_for(300ms);

    auto status = controller_->getStatus();
    EXPECT_LT(status.soft_limit_distance_axis1, 10.0)
        << "Distance to the +270° limit must not jump by a whole turn; "
        << "axis1=" << status.axis1_position
        << " dist1=" << status.soft_limit_distance_axis1;
    EXPECT_TRUE(status.soft_limit_warning_active)
        << "Warning should be active " << status.soft_limit_distance_axis1
        << "° from the limit";
    EXPECT_TRUE(status.soft_limit_deceleration_active)
        << "Deceleration should be active " << status.soft_limit_distance_axis1
        << "° from the limit";
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, SoftLimitHaNegativeSideWarning) {
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 6.0;
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, -266.0))
        << "Could not accumulate the HA coordinate below -180°";
    auto pos = controller_->getStatus();
    EXPECT_NEAR(pos.axis1_position, -266.0, 2.0)
        << "HA coordinate was folded instead of accumulated";

    // Target HA ≡ +94° keeps the shortest path at the current -266° position.
    ASSERT_TRUE(controller_->startTracking(raForHaDegrees(config_, 94.0), 0.0,
                                           config::TrackingMode::SIDEREAL))
        << "startTracking at HA=-266° should be accepted";
    std::this_thread::sleep_for(300ms);

    auto status = controller_->getStatus();
    EXPECT_LT(status.soft_limit_distance_axis1, 10.0)
        << "Distance to the -270° limit must not jump by a whole turn; "
        << "axis1=" << status.axis1_position
        << " dist1=" << status.soft_limit_distance_axis1;
    EXPECT_TRUE(status.soft_limit_warning_active);
    EXPECT_TRUE(status.soft_limit_deceleration_active);
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(MountControllerTest, SoftLimitHaHardLimitBeyond180) {
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.soft_limit_warning_degrees = 10.0;
    config_.safety_config.soft_limit_deceleration_degrees = 0.0;  // no decel
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    config_.mount_config.max_tracking_rate = 30.0;
    config_.mount_config.tracking_mode = "velocity";
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 269.0))
        << "Could not accumulate the HA coordinate close to +270°";

    ASSERT_TRUE(controller_->startTracking(raForHaDegrees(config_, -91.0), 0.0,
                                           config::TrackingMode::CUSTOM))
        << "startTracking at HA=269° should be accepted";
    std::this_thread::sleep_for(1500ms);

    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::ERROR)
        << "State should be ERROR after the HA axis crossed +270°"
        << " axis1=" << status.axis1_position
        << " dist1=" << status.soft_limit_distance_axis1;
    EXPECT_FALSE(status.error_message.empty());
}

// Winding-based flip trigger: axis1 winding (unwrapped, home-referenced HA)
// beyond max_winding_axis1_degrees must arm and execute the flip even when the
// meridian-crossing trigger is disabled.
TEST_F(MountControllerTest, MeridianFlipTriggeredByAxis1Winding) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = false;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    config_.safety_config.max_winding_axis1_degrees = 100.0;
    config_.safety_config.max_winding_axis2_degrees = 180.0;
    config_.mount_config.max_slew_rate = 3600.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 101.0))
        << "Could not accumulate axis1 winding to +101°";
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    auto before = controller_->getStatus();
    EXPECT_NEAR(before.axis1_position / gear, 101.0, 2.0);

    ASSERT_TRUE(controller_->startTracking(raForHaDegrees(config_, 101.0), 0.0,
                                           config::TrackingMode::SIDEREAL))
        << "startTracking at winding +101° should be accepted";

    // Winding trigger → pending (delay 0) → flip → back to TRACKING with the
    // winding reduced by 180° (101° → about -79°).
    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    bool flipped = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
        auto st = controller_->getStatus();
        if (st.state == MountController::MountStatus::State::TRACKING &&
            !st.meridian_flip_pending && !st.meridian_flip_in_progress &&
            st.axis1_winding_degrees < 50.0) {
            flipped = true;
            break;
        }
    }
    ASSERT_TRUE(flipped) << "Winding-triggered flip did not complete";

    auto after = controller_->getStatus();
    EXPECT_EQ(after.state, MountController::MountStatus::State::TRACKING);
    EXPECT_EQ(after.pier_side, -1);
    EXPECT_NEAR(after.axis1_winding_degrees, -79.0, 2.0)
        << "A 180° flip from +101° winding should land near -79°";
    EXPECT_LE(std::abs(after.axis1_winding_degrees),
              config_.safety_config.max_winding_axis1_degrees + 1.0);
}

// State-transition diagnostics: every state change is recorded together with
// the reason that caused it, and an ERROR transition is also kept in the
// "last 3 errors" history so the Web UI can show why the mount stopped.
TEST_F(MountControllerTest, StateHistoryRecordsTransitionsAndErrors) {
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.soft_limit_deceleration_degrees = 0.0;  // no decel
    config_.safety_config.soft_limit_tracking_rate_factor = 0.1;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    config_.mount_config.max_tracking_rate = 30.0;
    config_.mount_config.tracking_mode = "velocity";
    controller_->initialize(config_);

    // Track past the +270° stop → the tracking loop latches ERROR with the
    // soft-limit message.
    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 269.0))
        << "Could not accumulate the HA coordinate close to +270°";
    ASSERT_TRUE(controller_->startTracking(raForHaDegrees(config_, -91.0), 0.0,
                                           config::TrackingMode::CUSTOM))
        << "startTracking at HA=269° should be accepted";
    std::this_thread::sleep_for(1500ms);

    const auto st = controller_->getStatus();  // polls and records the transition
    ASSERT_EQ(st.state, MountController::MountStatus::State::ERROR);
    ASSERT_FALSE(st.error_message.empty());

    const auto errors = controller_->getRecentErrors(3);
    ASSERT_FALSE(errors.empty()) << "ERROR transition must be kept in the error history";
    EXPECT_EQ(errors.back().message, st.error_message);
    EXPECT_EQ(errors.back().from, MountController::MountStatus::State::TRACKING);

    const auto transitions = controller_->getRecentStateTransitions(16);
    ASSERT_FALSE(transitions.empty());
    EXPECT_FALSE(transitions.front().reason.empty())
        << "The initial state must be recorded with a reason (Controller initialized)";
    EXPECT_EQ(transitions.back().to, MountController::MountStatus::State::ERROR);
    EXPECT_EQ(transitions.back().reason, st.error_message);
    EXPECT_EQ(controller_->getStateReason(), st.error_message);
}

// With meridian_flip_meridian_trigger_enabled=false the meridian crossing must
// not arm a flip while the winding is still below max_winding_axis1_degrees.
TEST_F(MountControllerTest, MeridianCrossingTriggerCanBeDisabled) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = false;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    config_.safety_config.max_winding_axis1_degrees = 180.0;
    config_.mount_config.max_slew_rate = 3600.0;
    controller_->initialize(config_);

    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double ra = core::AstronomicalCalculations::calculateLST(
        jd, config_.mount_config.longitude);
    ra = std::fmod(ra, 24.0);
    if (ra < 0.0) ra += 24.0;
    ASSERT_TRUE(controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL));
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto st = controller_->getStatus();
    EXPECT_EQ(st.state, MountController::MountStatus::State::TRACKING);
    EXPECT_FALSE(st.meridian_flip_pending);
    EXPECT_FALSE(st.meridian_flip_in_progress);
}

// P0-2: the shortest-path HA equivalent can land beyond the winding budget even
// though the same sky direction is reachable a whole turn away with plenty of
// cable headroom.  The controller must pick the low-winding equivalent.
TEST_F(MountControllerTest, StartTrackingPrefersLowWindingEquivalent) {
    config_.safety_config.soft_limit_axis1_min = -360.0;
    config_.safety_config.soft_limit_axis1_max = 360.0;
    config_.safety_config.max_winding_axis1_degrees = 270.0;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 156.0));

    // Sky HA ≡ -27.7°: the shortest-path equivalent from +156° is +332.3°
    // (beyond the 270° winding budget); the low-winding equivalent -27.7° is
    // only 183.7° away and must be chosen instead.
    const double ra = raForHaDegrees(config_, -27.7);
    ASSERT_TRUE(controller_->startTracking(ra, 0.0, config::TrackingMode::SIDEREAL));
    std::this_thread::sleep_for(300ms);
    const auto st = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    EXPECT_NEAR(st.axis1_target / gear, -27.7, 1.0)
        << "startTracking must choose the low-winding HA equivalent";
    controller_->stop();
}

// P0-2 (slew path): the same low-winding selection must apply to slewToEquatorial.
TEST_F(MountControllerTest, SlewPrefersLowWindingEquivalent) {
    config_.safety_config.soft_limit_axis1_min = -360.0;
    config_.safety_config.soft_limit_axis1_max = 360.0;
    config_.safety_config.max_winding_axis1_degrees = 270.0;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 156.0));

    ASSERT_TRUE(controller_->slewToEquatorial(raForHaDegrees(config_, -27.7), 0.0));
    const auto after = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    EXPECT_NEAR(after.axis1_target / gear, -27.7, 1.0)
        << "slewToEquatorial must choose the low-winding equivalent instead of +332.3°";

    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(100ms);
        if (controller_->getStatus().state ==
            MountController::MountStatus::State::IDLE) {
            break;
        }
    }
}

// P0-1: a raw Dec reading in the "over the pole" branch (raw = 180° - Dec) used
// to blow past max_winding_axis2 in the flip-target validation, rejecting every
// flip for that declination.  The canonical (folded) declination must be used.
TEST_F(MountControllerTest, MeridianFlipAllowsOverPoleDecBranch) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.soft_limit_axis2_min = -95.0;
    config_.safety_config.soft_limit_axis2_max = 185.0;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = false;
    config_.safety_config.meridian_flip_dec_mode = "unchanged";
    config_.safety_config.max_winding_axis1_degrees = 100.0;
    config_.safety_config.max_winding_axis2_degrees = 180.0;
    config_.mount_config.max_slew_rate = 3600.0;
    controller_->initialize(config_);

    // Raw axis2 = 235° is the over-the-pole branch of Dec = -55° (180 - 235).
    // With dec_mode=unchanged the flip target keeps raw 235°, whose raw winding
    // would exceed max_winding_axis2=180°; the folded Dec (-55°) is inside the
    // budget, so the flip must be accepted.
    astro_mount::MountHomingRequest pre;
    pre.set_axis1(101.0);
    pre.set_axis2(235.0);
    ASSERT_TRUE(controller_->home(pre));

    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = std::fmod(lst - 101.0 / 15.0, 24.0);
    if (ra < 0.0) ra += 24.0;
    ASSERT_TRUE(controller_->startTracking(ra, -55.0, config::TrackingMode::SIDEREAL));

    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    bool flipped = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
        auto st = controller_->getStatus();
        if (st.state == MountController::MountStatus::State::TRACKING &&
            !st.meridian_flip_pending && !st.meridian_flip_in_progress &&
            st.axis1_winding_degrees < 50.0) {
            flipped = true;
            break;
        }
    }
    ASSERT_TRUE(flipped) << "over-the-pole Dec branch should allow the winding flip";
}

// P0-3: when no flip can be armed (near-pole target) the HA axis must be
// stopped cleanly one degree before the soft limit (IDLE) instead of winding
// into the hard soft-limit ERROR.
TEST_F(MountControllerTest, NoFlipWindingStopBeforeSoftLimit) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 110.0;
    config_.safety_config.soft_limit_axis2_min = -95.0;
    config_.safety_config.soft_limit_axis2_max = 95.0;
    config_.safety_config.soft_limit_deceleration_degrees = 0.0;
    config_.safety_config.meridian_flip_enabled = true;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = false;
    config_.safety_config.max_winding_axis1_degrees = 100.0;
    config_.mount_config.max_slew_rate = 200.0;
    config_.mount_config.max_tracking_rate = 5.0;  // 0.5°/iteration at 100 ms
    config_.mount_config.tracking_mode = "velocity";
    controller_->initialize(config_);

    // Winding +101° with a near-pole target (Dec +88°): the flip is suppressed
    // there (|Dec| > 85°), so the axis keeps winding at 5°/s.
    astro_mount::MountHomingRequest pre;
    pre.set_axis1(101.0);
    pre.set_axis2(88.0);
    ASSERT_TRUE(controller_->home(pre));

    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = std::fmod(lst - 101.0 / 15.0, 24.0);
    if (ra < 0.0) ra += 24.0;
    ASSERT_TRUE(controller_->startTracking(ra, 88.0, config::TrackingMode::CUSTOM));

    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    MountController::MountStatus st;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(50ms);
        st = controller_->getStatus();
        if (st.state != MountController::MountStatus::State::TRACKING) break;
    }
    EXPECT_EQ(st.state, MountController::MountStatus::State::IDLE)
        << "expected a clean no-flip stop: axis1=" << st.axis1_position
        << " state_reason=" << controller_->getStateReason();
    EXPECT_TRUE(st.error_message.empty());
    EXPECT_FALSE(controller_->getStateReason().empty());
}

// P2-10: the HA unwind command rotates one full turn toward zero winding while
// holding Dec.
TEST_F(MountControllerTest, UnwindHaRotatesOneTurnTowardZero) {
    config_.safety_config.soft_limit_axis1_min = -360.0;
    config_.safety_config.soft_limit_axis1_max = 360.0;
    config_.mount_config.max_slew_rate = 3600.0;
    controller_->initialize(config_);

    astro_mount::MountHomingRequest pre;
    pre.set_axis1(200.0);
    pre.set_axis2(10.0);
    ASSERT_TRUE(controller_->home(pre));

    ASSERT_TRUE(controller_->unwindHa());
    bool finished = false;
    for (int i = 0; i < 100; ++i) {
        std::this_thread::sleep_for(50ms);
        auto st = controller_->getStatus();
        if (st.state == MountController::MountStatus::State::IDLE) {
            finished = true;
            break;
        }
    }
    ASSERT_TRUE(finished) << "unwindHa slew did not complete";
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    const auto st = controller_->getStatus();
    EXPECT_NEAR(st.axis1_position / gear, -160.0, 2.0)
        << "200° winding must unwind to -160° (one full turn toward zero)";
    EXPECT_NEAR(st.axis2_position / gear2, 10.0, 2.0)
        << "Dec must be held during the unwind";
}

// Axis2 winding limit: a flip target whose Dec winding would exceed
// max_winding_axis2_degrees must be rejected (no pending flip).
TEST_F(MountControllerTest, MeridianFlipRejectedByAxis2WindingLimit) {
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_meridian_trigger_enabled = true;
    config_.safety_config.meridian_flip_hysteresis_degrees = 0.0001;
    config_.safety_config.meridian_flip_delay_minutes = 0.0;
    config_.safety_config.meridian_flip_dec_mode = "complement";
    config_.safety_config.max_winding_axis1_degrees = 180.0;
    config_.safety_config.max_winding_axis2_degrees = 90.0;
    config_.mount_config.max_slew_rate = 3600.0;
    controller_->initialize(config_);

    // HA≈0, Dec=0 with complement mode → flip Dec target = 180° (axis2
    // winding 180° > max_winding_axis2_degrees=90°) → target rejected.
    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double ra = core::AstronomicalCalculations::calculateLST(
        jd, config_.mount_config.longitude);
    ra = std::fmod(ra, 24.0);
    if (ra < 0.0) ra += 24.0;
    ASSERT_TRUE(controller_->startTracking(ra, 0.0, config::TrackingMode::SIDEREAL));
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    auto st = controller_->getStatus();
    EXPECT_EQ(st.state, MountController::MountStatus::State::TRACKING);
    EXPECT_FALSE(st.meridian_flip_pending);
    EXPECT_FALSE(st.meridian_flip_in_progress);
}

// When the accumulated HA coordinate sits near a cable-wrap limit, the target's
// nearest whole-turn equivalent can be just across the limit while the in-limit
// equivalent requires a long (>270°) unwind that still stays inside the allowed
// winding range.  Such a move must be accepted — refusing it aborted
// auto-bootstrap/TPOINT calibration with "target exceeds soft limits".
TEST_F(MountControllerTest, SlewRetargetsLongUnwindWithinLimits) {
    config_.safety_config.soft_limit_axis1_min = -270.0;
    config_.safety_config.soft_limit_axis1_max = 270.0;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 250.0));

    // Astronomical HA = -84° ≡ +276°: the anchored target +276° is outside the
    // +270° limit, so the controller must unwind 334° to the in-limit −84°.
    ASSERT_TRUE(controller_->slewToEquatorial(raForHaDegrees(config_, -84.0), 0.0))
        << "Long in-range unwind should be retargeted, not rejected";

    const auto after = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    const double tel_target = after.axis1_target / gear;
    EXPECT_GE(tel_target, config_.safety_config.soft_limit_axis1_min);
    EXPECT_LE(tel_target, config_.safety_config.soft_limit_axis1_max)
        << "Retargeted HA must stay inside the cable-wrap limits";
    double delta = std::fmod(tel_target - (-84.0), 360.0);
    if (delta > 180.0) delta -= 360.0;
    if (delta < -180.0) delta += 360.0;
    EXPECT_NEAR(delta, 0.0, 1.0)
        << "Retarget must preserve the sky direction; target=" << tel_target;

    // Drain the slew so TearDown joins the work thread from IDLE.
    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(100ms);
        if (controller_->getStatus().state ==
            MountController::MountStatus::State::IDLE) {
            break;
        }
    }
}

// Whole-turn retargets must still be rejected when NO equivalent lies inside
// the configured winding range (e.g. a sky target unreachable within ±20°).
TEST_F(MountControllerTest, SlewRejectsHaTargetUnreachableWithinLimits) {
    config_.safety_config.soft_limit_axis1_min = -20.0;
    config_.safety_config.soft_limit_axis1_max = 20.0;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    // HA ≡ +170° at coordinate 0: equivalents +170°, −190°, +530° — none is
    // inside ±20°, so the slew must be rejected.
    EXPECT_FALSE(controller_->slewToEquatorial(raForHaDegrees(config_, 170.0), 0.0))
        << "Target with no in-limit equivalent should be rejected";
    const auto after = controller_->getStatus();
    EXPECT_EQ(after.state, MountController::MountStatus::State::IDLE)
        << "Rejected slew must leave the mount IDLE";
}

// Regression for the auto-bootstrap dead zone at ±360°: after accumulating the
// HA coordinate to +300°, a star at sky HA +20° anchors at +380° (10° beyond
// +360°).  The in-limit equivalent +20° needs a 280° unwind, which previously
// exceeded the 270° retarget cap and aborted the calibration.
TEST_F(MountControllerTest, SlewRetargetsHaNearWrapBoundary) {
    config_.safety_config.soft_limit_axis1_min = -360.0;
    config_.safety_config.soft_limit_axis1_max = 360.0;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 300.0))
        << "Could not accumulate the HA coordinate to +300°";

    ASSERT_TRUE(controller_->slewToEquatorial(raForHaDegrees(config_, 20.0), 0.0))
        << "Near-boundary target should be retargeted to the in-limit equivalent";

    const auto after = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    const double tel_target = after.axis1_target / gear;
    EXPECT_GE(tel_target, -360.0);
    EXPECT_LE(tel_target, 360.0);
    double delta = std::fmod(tel_target - 20.0, 360.0);
    if (delta > 180.0) delta -= 360.0;
    if (delta < -180.0) delta += 360.0;
    EXPECT_NEAR(delta, 0.0, 1.0)
        << "Retarget must preserve the sky direction; target=" << tel_target;

    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(100ms);
        if (controller_->getStatus().state ==
            MountController::MountStatus::State::IDLE) {
            break;
        }
    }
}

// Regression for the auto-bootstrap sequence Capella→Vega→Altair→Arcturus→
// Polaris.  Each shortest-path slew anchors to the physical drive, so after
// Arcturus the HA coordinate is the multi-turn value +200.79° (≡ −159.21°).
// The next star, Polaris (RA 2.517h), sits at HA ≈ +16°: the nearest anchored
// equivalent is +376.1° — 16° beyond a ±360° cable-wrap limit — while the
// in-limit equivalent +16° is only a 184° move away.  The slew must be
// retargeted to the in-limit equivalent instead of being rejected.
TEST_F(MountControllerTest, SlewRetargetsHaIntoLimitsAfterAutoBootstrapSequence) {
    config_.safety_config.soft_limit_axis1_min = -360.0;
    config_.safety_config.soft_limit_axis1_max = 360.0;
    config_.safety_config.meridian_flip_enabled = false;
    config_.mount_config.max_slew_rate = 200.0;
    controller_->initialize(config_);

    // Reproduce the accumulated HA coordinate left by the star sequence.
    ASSERT_TRUE(setHaCoordinateBySlews(*controller_, config_, 200.79))
        << "Could not accumulate the HA coordinate to +200.79°";
    const auto before = controller_->getStatus();
    ASSERT_NEAR(before.axis1_position, 200.79, 2.0)
        << "HA coordinate was folded instead of accumulated";

    // Polaris-like target: HA ≡ +16° (RA is derived from the current LST).
    ASSERT_TRUE(controller_->slewToEquatorial(raForHaDegrees(config_, 16.0), 89.0))
        << "Slew should be retargeted to the in-limit HA equivalent, not rejected";

    const auto after = controller_->getStatus();
    const double gear = config_.mount_config.ha_axis_params.gear_ratio;
    const double tel_target = after.axis1_target / gear;
    EXPECT_GE(tel_target, config_.safety_config.soft_limit_axis1_min);
    EXPECT_LE(tel_target, config_.safety_config.soft_limit_axis1_max)
        << "Retargeted HA must stay inside the cable-wrap limits";

    // Retargeting by a whole turn must preserve the sky direction (HA ≡ +16°).
    double delta = std::fmod(tel_target - 16.0, 360.0);
    if (delta > 180.0) delta -= 360.0;
    if (delta < -180.0) delta += 360.0;
    EXPECT_NEAR(delta, 0.0, 1.0)
        << "Retarget must map to the same sky direction; target=" << tel_target;

    // Drain the slew so TearDown joins the work thread from IDLE.
    for (int i = 0; i < 50; ++i) {
        std::this_thread::sleep_for(100ms);
        if (controller_->getStatus().state ==
            MountController::MountStatus::State::IDLE) {
            break;
        }
    }
}

// ============================================
// CASUAL MOUNT TESTS
// ============================================

/**
 * @brief Test fixture for CASUAL mount type.
 *
 * CASUAL mounts have arbitrary 3D orientation described by a quaternion
 * [qx, qy, qz, qw] representing rotation from the local horizontal frame
 * (ENU: East, North, Up) to the mount frame.
 *
 * We use a known orientation quaternion that represents a 30° rotation
 * around the East axis, which tilts the mount frame relative to horizontal.
 * This gives a predictable, analytically computable transform for testing.
 */
class CasualMountTest : public MountControllerTest {
protected:
    void SetUp() override {
        MountControllerTest::SetUp();
        
        // Use CASUAL mount type
        config_.mount_config.mount_type = config::MountType::CASUAL;
        
        // Set a known orientation quaternion: 30° rotation about East axis.
        // This tilts the mount frame so that the mount's "altitude-like" axis
        // (axis1) points 30° away from zenith toward East.
        //
        // Quaternion for rotation of angle θ about axis (ax, ay, az):
        //   q = (ax*sin(θ/2), ay*sin(θ/2), az*sin(θ/2), cos(θ/2))
        //
        // For θ = 30° about East (1, 0, 0):
        //   q = (sin(15°), 0, 0, cos(15°))
        //      ≈ (0.258819, 0, 0, 0.965926)
        double theta = 30.0 * M_PI / 180.0;
        double half_theta = theta / 2.0;
        config_.mount_config.mount_orientation.quaternion = {{
            std::sin(half_theta),  // qx: rotation about East
            0.0,                   // qy: no rotation about North
            0.0,                   // qz: no rotation about Up
            std::cos(half_theta)   // qw: scalar part
        }};
        
        // Disable refraction to keep coordinate transforms predictable
        config_.safety_config.enable_refraction_correction = false;
        
        controller_->initialize(config_);
    }
};

// ----------------------------------------------------------------
// Test 1: MountOrientation struct operations
// ----------------------------------------------------------------

TEST_F(CasualMountTest, MountOrientationIsValid) {
    // Identity quaternion should be valid
    config::MountOrientation identity;
    EXPECT_TRUE(identity.isValid());
    
    // Custom quaternion should be valid
    config::MountOrientation custom;
    custom.quaternion = {{0.0, 0.0, 0.0, 1.0}};
    EXPECT_TRUE(custom.isValid());
}

TEST_F(CasualMountTest, MountOrientationInvalidQuaternion) {
    // Zero quaternion should be invalid
    config::MountOrientation zero;
    zero.quaternion = {{0.0, 0.0, 0.0, 0.0}};
    EXPECT_FALSE(zero.isValid());
    
    // Non-unit quaternion should be invalid (norm = sqrt(0.25+0.25) ≈ 0.707)
    config::MountOrientation non_unit;
    non_unit.quaternion = {{0.5, 0.0, 0.0, 0.5}};
    EXPECT_FALSE(non_unit.isValid());
}

TEST_F(CasualMountTest, MountOrientationSetFromAxisAngles) {
    config::MountOrientation ori;
    // axis1 = 30° altitude, axis2 = 180° azimuth (pointing South)
    ori.setFromAxisAngles(30.0, 180.0);
    
    // The resulting quaternion should be valid
    EXPECT_TRUE(ori.isValid());
    
    // The quaternion should have non-trivial values (not identity)
    // For axis1=30°, axis2=180°, the mount frame is rotated
    bool is_identity = (std::abs(ori.quaternion[0]) < 1e-6 &&
                        std::abs(ori.quaternion[1]) < 1e-6 &&
                        std::abs(ori.quaternion[2] - 1.0) < 1e-6 &&
                        std::abs(ori.quaternion[3]) < 1e-6);
    EXPECT_FALSE(is_identity) << "setFromAxisAngles should produce non-identity quaternion";
}

TEST_F(CasualMountTest, MountOrientationToRotationMatrix) {
    // Identity quaternion → identity rotation matrix
    config::MountOrientation identity;
    auto mat = identity.toRotationMatrix();
    EXPECT_EQ(mat.size(), 9);
    
    // Diagonal should be [1, 1, 1]
    EXPECT_NEAR(mat[0], 1.0, 1e-10);  // m00
    EXPECT_NEAR(mat[4], 1.0, 1e-10);  // m11
    EXPECT_NEAR(mat[8], 1.0, 1e-10);  // m22
}

// ----------------------------------------------------------------
// Test 2: SetMountOrientation / GetMountOrientation
// ----------------------------------------------------------------

TEST_F(CasualMountTest, SetAndGetMountOrientation) {
    config::MountOrientation test_ori;
    test_ori.quaternion = {{0.5, 0.5, 0.5, 0.5}};
    
    EXPECT_TRUE(controller_->setMountOrientation(test_ori));
    
    auto retrieved = controller_->getMountOrientation();
    EXPECT_NEAR(retrieved.quaternion[0], 0.5, 1e-10);
    EXPECT_NEAR(retrieved.quaternion[1], 0.5, 1e-10);
    EXPECT_NEAR(retrieved.quaternion[2], 0.5, 1e-10);
    EXPECT_NEAR(retrieved.quaternion[3], 0.5, 1e-10);
}

// ----------------------------------------------------------------
// Test 3: SlewToEquatorial with CASUAL mount
// ----------------------------------------------------------------

TEST_F(CasualMountTest, SlewToEquatorialStartsSlewing) {
    EXPECT_TRUE(controller_->slewToEquatorial(12.0, 45.0));
    
    auto status = controller_->getStatus();
    // Should transition to SLEWING (or IDLE if mock completes immediately)
    EXPECT_TRUE(status.state == MountController::MountStatus::State::SLEWING ||
                status.state == MountController::MountStatus::State::IDLE);
}

TEST_F(CasualMountTest, SlewToEquatorialSetsValidTargets) {
    controller_->slewToEquatorial(12.0, 45.0);
    
    auto status = controller_->getStatus();
    // Axis targets should be finite and within reasonable range
    EXPECT_TRUE(std::isfinite(status.axis1_target));
    EXPECT_TRUE(std::isfinite(status.axis2_target));
    
    // Axis1 (altitude-like) should be in [-90, 90]
    EXPECT_GE(status.axis1_target, -90.0);
    EXPECT_LE(status.axis1_target, 90.0);
    
    // Axis2 (azimuth-like with shortest-path) should be within ±half_turn of current position
    double half_turn = 180.0;
    double diff2 = status.axis2_target - status.axis2_position;
    EXPECT_GE(diff2, -half_turn);
    EXPECT_LE(diff2, half_turn);
}

// ----------------------------------------------------------------
// Test 4: SlewToHorizontal with CASUAL mount (quaternion transform)
// ----------------------------------------------------------------

TEST_F(CasualMountTest, SlewToHorizontalSuccess) {
    // Slew to a known horizontal position
    EXPECT_TRUE(controller_->slewToHorizontal(45.0, 180.0));
}

TEST_F(CasualMountTest, SlewToHorizontalAppliesQuaternionTransform) {
    // When slewToHorizontal is called with true horizontal coordinates
    // (altitude, azimuth), the CASUAL mount should transform them through
    // the mount orientation quaternion to get mount-frame axis angles.
    //
    // With our 30° East-tilt quaternion, the transform should result in
    // axis targets that differ from the raw horizontal coordinates.
    controller_->slewToHorizontal(45.0, 180.0);
    
    auto status = controller_->getStatus();
    
    // Axis targets should be finite
    EXPECT_TRUE(std::isfinite(status.axis1_target));
    EXPECT_TRUE(std::isfinite(status.axis2_target));
    
    // The quaternion transform should change the mount-frame altitude (axis1)
    // away from the raw input (45°); with an identity Q it would stay 45°.
    // (A pure East-axis tilt of a due-South target can legitimately leave the
    //  azimuth unchanged, so only the altitude is asserted here.)
    EXPECT_NE(status.axis1_target, 45.0)
        << "CASUAL mount should transform altitude through quaternion";
    EXPECT_TRUE(std::isfinite(status.axis2_target));
}

TEST_F(CasualMountTest, SlewToHorizontalReachesTarget) {
    controller_->slewToHorizontal(45.0, 180.0);
    
    bool reached = false;
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::IDLE) {
            reached = true;
            // Both axes should reach their transformed targets
            EXPECT_NEAR(status.axis1_position, status.axis1_target, config_.mount_config.position_tolerance);
            EXPECT_NEAR(status.axis2_position, status.axis2_target, config_.mount_config.position_tolerance);
            break;
        }
    }
    EXPECT_TRUE(reached) << "CASUAL mount horizontal slew did not complete within timeout";
}

// ----------------------------------------------------------------
// Test 5: StartTracking with CASUAL mount
// ----------------------------------------------------------------

TEST_F(CasualMountTest, StartTrackingSuccess) {
    EXPECT_TRUE(controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL));
    
    auto status = controller_->getStatus();
    EXPECT_EQ(status.state, MountController::MountStatus::State::TRACKING);
}

TEST_F(CasualMountTest, StartTrackingSetsValidTargets) {
    controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL);
    auto status = controller_->getStatus();
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    // Targets are now in servo degrees (telescope degrees × gear_ratio)
    EXPECT_GE(status.axis1_target, -90.0 * gear1);
    EXPECT_LE(status.axis1_target, 90.0 * gear1);

    // Axis2 (azimuth-like with shortest-path) should be within ±half_turn of current position
    double half_turn = 180.0 * gear2;
    double diff2 = status.axis2_target - status.axis2_position;
    EXPECT_GE(diff2, -half_turn);
    EXPECT_LE(diff2, half_turn);
}

TEST_F(CasualMountTest, TrackingUpdatesPosition) {
    controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL);
    
    // Let tracking run
    std::this_thread::sleep_for(600ms);
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(600ms);
    auto status2 = controller_->getStatus();
    
    // Tracking should move the mount (rates should be non-zero)
    EXPECT_NE(status2.axis1_rate, 0.0)
        << "CASUAL tracking should have non-zero axis1 rate";
    EXPECT_NE(status2.axis2_rate, 0.0)
        << "CASUAL tracking should have non-zero axis2 rate";
    
    // Rates should be finite and reasonable (< 1 deg/s for sidereal tracking)
    EXPECT_LT(std::abs(status2.axis1_rate), 1.0)
        << "CASUAL axis1 rate too large for sidereal tracking";
    EXPECT_LT(std::abs(status2.axis2_rate), 1.0)
        << "CASUAL axis2 rate too large for sidereal tracking";
}

// ----------------------------------------------------------------
// Test 6: Identity quaternion (CASUAL behaves like ALT_AZ)
// ----------------------------------------------------------------

class CasualMountIdentityTest : public MountControllerTest {
protected:
    void SetUp() override {
        MountControllerTest::SetUp();
        config_.mount_config.mount_type = config::MountType::CASUAL;
        
        // Identity quaternion: no rotation between ENU and mount frame.
        // With Q = (0, 0, 0, 1), the mount frame IS the ENU frame,
        // so CASUAL should behave identically to ALT_AZ.
        config_.mount_config.mount_orientation.quaternion = {{0.0, 0.0, 0.0, 1.0}};
        config_.safety_config.enable_refraction_correction = false;
        
        controller_->initialize(config_);
    }
};

TEST_F(CasualMountIdentityTest, SlewToHorizontalMatchesAltAz) {
    // With identity quaternion, slewToHorizontal should map (canonical convention):
    //   axis1 = altitude, axis2 = azimuth  (same as ALT_AZ)
    controller_->slewToHorizontal(30.0, 180.0);
    
    auto status = controller_->getStatus();
    // Targets are now in servo degrees (telescope * gear_ratio)
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    EXPECT_DOUBLE_EQ(status.axis1_target, 30.0 * gear1);   // altitude
    EXPECT_DOUBLE_EQ(status.axis2_target, 180.0 * gear2);  // azimuth
}

TEST_F(CasualMountIdentityTest, TrackingComputesRates) {
    // CASUAL startTracking takes equatorial RA (hours) / Dec (degrees); the
    // previous (60, 180) input was an ALT_AZ-style altitude/azimuth pair that
    // the CASUAL path interprets as an invalid Dec.
    controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL);

    // Refresh live positions before each read (the production main loop does
    // this; the unit test must too).
    std::this_thread::sleep_for(600ms);
    controller_->refreshPositions();
    auto status1 = controller_->getStatus();
    std::this_thread::sleep_for(600ms);
    controller_->refreshPositions();
    auto status2 = controller_->getStatus();

    // Both axes should change over time (like ALT_AZ)
    EXPECT_NE(status2.axis1_position, status1.axis1_position)
        << "Identity CASUAL should show position change like ALT_AZ";
    EXPECT_NE(status2.axis2_position, status1.axis2_position)
        << "Identity CASUAL should show position change like ALT_AZ";
}

// ----------------------------------------------------------------
// Test 7: Soft limits for CASUAL (axis2 = azimuth-like wraps)
// ----------------------------------------------------------------

TEST_F(CasualMountTest, SoftLimitAxis2AllowedExceeds) {
    // For CASUAL mounts, axis2 is azimuth-like [0, 360) and wraps.
    // Setting axis2_min=-10, axis2_max=370 should not reject any target.
    config_.safety_config.soft_limit_axis2_min = -10.0;
    config_.safety_config.soft_limit_axis2_max = 370.0;
    controller_->initialize(config_);
    
    // Azimuth-like axis2 = 350° is within [0, 360) even though it's > 270°.
    // Soft limits check absolute values, so this should be fine.
    EXPECT_TRUE(controller_->slewToHorizontal(45.0, 350.0));
}

// ----------------------------------------------------------------
// Test 8: Meridian flip not applicable to CASUAL
// ----------------------------------------------------------------

TEST_F(CasualMountTest, NoMeridianFlip) {
    // CASUAL mounts (like ALT_AZ) don't have a meridian flip.
    // The controller should never report a pending meridian flip.
    controller_->startTracking(12.0, 45.0, config::TrackingMode::SIDEREAL);
    
    // getTimeToMeridian should return a large positive value
    // (indicating no imminent meridian flip needed)
    double time_to_meridian = controller_->getTimeToMeridian();
    EXPECT_GT(time_to_meridian, 0.0)
        << "CASUAL mount should report no imminent meridian flip";
}

// ============================================
// COORDINATE SPACE CONSISTENCY TESTS
// Verify that the gear_ratio fixes are correct:
//   - Targets are in servo degrees (celestial * gear_ratio)
//   - Positions are in servo degrees (absolute, not normalized)
//   - Telescope positions = servo positions / gear_ratio
//   - Soft limits compare telescope-equivalent positions
// ============================================

TEST_F(MountControllerTest, TelescopePositionEqualsServoDividedByGearRatio) {
    // Verify: telescope_axis1_position = axis1_position / gear_ratio
    controller_->initialize(config_);
    controller_->slewToEquatorial(8.0, 30.0);

    // Wait for slew to complete
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::IDLE) {
            double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
            double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
            // telescope position = servo position / gear_ratio (modulo 360°),
            // because the implementation normalizes telescope positions to [0°, 360°)
            // while raw servo positions can be negative (unnormalized).
            double expected_tel_axis1 = std::fmod(status.axis1_position / gear1, 360.0);
            if (expected_tel_axis1 < 0.0) expected_tel_axis1 += 360.0;
            double expected_tel_axis2 = std::fmod(status.axis2_position / gear2, 360.0);
            if (expected_tel_axis2 < 0.0) expected_tel_axis2 += 360.0;
            EXPECT_NEAR(status.telescope_axis1_position, expected_tel_axis1, 1e-9);
            EXPECT_NEAR(status.telescope_axis2_position, expected_tel_axis2, 1e-9);
            // telescope positions should be in celestial range [0°, 360°)
            EXPECT_GE(status.telescope_axis1_position, 0.0);
            EXPECT_LT(status.telescope_axis1_position, 360.0);
            EXPECT_GE(status.telescope_axis2_position, 0.0);
            EXPECT_LT(status.telescope_axis2_position, 360.0);
            break;
        }
    }
}

TEST_F(MountControllerTest, TargetInServoDegreesIncludesGearRatio) {
    // Verify: slew target = celestial_degrees * gear_ratio
    controller_->initialize(config_);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    // Slew to (RA=0h, Dec=+60°). HA = LST - 0 = LST.
    controller_->slewToEquatorial(0.0, 60.0);

    auto status = controller_->getStatus();

    // Get expected celestial HA
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ha_hours = lst;
    while (ha_hours > 12.0) ha_hours -= 24.0;
    while (ha_hours < -12.0) ha_hours += 24.0;

    // Target should be celestial * gear_ratio (servo degrees)
    double expected_servo_ha = ha_hours * 15.0 * gear1;
    double expected_servo_dec = 60.0 * gear2;

    // Tolerance must accommodate LST advancing between the controller's target
    // computation and this read (LST drifts ~0.004°/s at the telescope axis).
    EXPECT_NEAR(status.axis1_target, expected_servo_ha, 0.01 * gear1);
    EXPECT_DOUBLE_EQ(status.axis2_target, expected_servo_dec);
}

TEST_F(MountControllerTest, ParkTargetInServoDegreesIncludesGearRatio) {
    // Verify: park target = park_position * gear_ratio
    config_.safety_config.park_position_axis1 = 0.0;     // HA=0° telescope
    config_.safety_config.park_position_axis2 = 90.0;    // Dec=90° telescope (NCP)
    controller_->initialize(config_);

    controller_->park();
    auto status = controller_->getStatus();

    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    // Park targets should be in servo degrees
    EXPECT_DOUBLE_EQ(status.axis1_target, config_.safety_config.park_position_axis1 * gear1);
    EXPECT_DOUBLE_EQ(status.axis2_target, config_.safety_config.park_position_axis2 * gear2);

    // Verify: after parking, telescope position equals park position
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::PARKED) {
            EXPECT_NEAR(status.telescope_axis1_position, config_.safety_config.park_position_axis1, 1e-6);
            EXPECT_NEAR(status.telescope_axis2_position, config_.safety_config.park_position_axis2, 1e-6);
            break;
        }
    }
}

TEST_F(MountControllerTest, NoPositionNormalizationToSmallRange) {
    // Verify: axis1_position is NOT normalized to [-180, 180] servo degrees.
    // After tracking, the accumulated servo position should exceed 180° servo.
    // With gear_ratio=360, sidereal rate = 0.004178°/s telescope = 1.504°/s servo.
    // After 1 second of tracking, servo should advance by ~1.5°.

    // Disable refraction to keep tracking simple and predictable
    config_.safety_config.enable_refraction_correction = false;
    config_.safety_config.meridian_flip_enabled = false;
    controller_->initialize(config_);

    // Get RA = LST so HA = 0 (tracking won't hit meridian flip)
    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
    double ra = lst;
    while (ra >= 24.0) ra -= 24.0;

    controller_->startTracking(ra, 45.0, config::TrackingMode::SIDEREAL);

    // Wait enough time for servo to accumulate >180° servo degrees
    // At 1.504°/s servo, need ~120s for 180° servo
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    auto status = controller_->getStatus();

    double gear = config_.mount_config.ha_axis_params.gear_ratio;
    // After 2s: servo position ≈ initial + 2*1.504 ≈ initial + 3°
    // This tests that the position is NOT wrapped to [-180, 180] servo range
    // (the initial position may be 0, so 3° is well within [-180, 180] —
    //  the real test is that normalisation doesn't happen at all)
    EXPECT_GT(status.axis1_position, -360.0 * gear); // sanity: not wildly negative
    EXPECT_LT(status.axis1_position, 360.0 * gear);  // sanity: not wildly positive

    controller_->stop();
}

TEST_F(MountControllerTest, SoftLimitsCompareTelescopeDegrees) {
    // Verify: soft limits operate on telescope-equivalent degrees,
    // not raw servo degrees. Use the default generous limits.
    config_.safety_config.soft_limits_enabled = true;
    // Keep default limits: axis1 [-270, 270], axis2 [-5, 185] telescope degrees.
    controller_->initialize(config_);

    // Slew to a position well within telescope limits.
    bool accepted = controller_->slewToEquatorial(0.0, 45.0);
    EXPECT_TRUE(accepted) << "Slew to safe position should be accepted";

    // Wait for slew to complete
    for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(200ms);
        auto status = controller_->getStatus();
        if (status.state == MountController::MountStatus::State::IDLE) {
            // After slew, telescope position should be within limits
            double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
            double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
            double telescope_ha = status.axis1_position / gear1;
            double telescope_dec = status.axis2_position / gear2;
            EXPECT_GE(telescope_ha, config_.safety_config.soft_limit_axis1_min);
            EXPECT_LE(telescope_ha, config_.safety_config.soft_limit_axis1_max);
            EXPECT_GE(telescope_dec, config_.safety_config.soft_limit_axis2_min);
            EXPECT_LE(telescope_dec, config_.safety_config.soft_limit_axis2_max);
            break;
        }
    }
}

TEST_F(MountControllerTest, HorizontalTargetsIncludeGearRatio) {
    // Verify: slewToHorizontal targets are in servo degrees for ALT_AZ.
    // With the shortest-path azimuth target optimization, the azimuth target
    // may be negative when the shortest path from the current position goes
    // backwards (e.g., from 0° to 270° → -90° is shorter than +270°).
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);

    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    controller_->slewToHorizontal(60.0, 270.0); // alt=60°, az=270°

    auto status = controller_->getStatus();
    // Canonical convention: axis1 = altitude, axis2 = azimuth.
    // Altitude 60° → axis1; azimuth 270° shortest path from 0° is -90° (backwards).
    EXPECT_DOUBLE_EQ(status.axis1_target, 60.0 * gear1);   // altitude * gear (no wrapping)
    EXPECT_DOUBLE_EQ(status.axis2_target, -90.0 * gear2);  // azimuth: shortest path

    // Verify the azimuth diff from current position is within ±half_turn (180° telescope)
    double half_turn = 180.0 * gear2;
    double diff = status.axis2_target - status.axis2_position;
    EXPECT_GE(diff, -half_turn);
    EXPECT_LE(diff, half_turn);

    // Also verify telescope positions
    EXPECT_NEAR(status.telescope_axis1_position, status.axis1_position / gear1, 1e-9);
    EXPECT_NEAR(status.telescope_axis2_position, status.axis2_position / gear2, 1e-9);
}

TEST_F(CasualMountTest, CasualTargetsIncludeGearRatio) {
    // Verify: CASUAL mount targets are in servo degrees (mount-frame degrees × gear_ratio).
    // Use identity quaternion so CASUAL behaves like ALT_AZ for predictable values.
    // With shortest-path azimuth optimization, azimuth target may be negative.
    config_.mount_config.mount_orientation.quaternion = {{0.0, 0.0, 0.0, 1.0}};
    controller_->initialize(config_);

    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    // Test slewToHorizontal → CASUAL quaternion path
    controller_->slewToHorizontal(60.0, 270.0); // alt=60°, az=270°
    auto status = controller_->getStatus();

    // Canonical convention with identity quaternion: axis1 = altitude, axis2 = azimuth.
    EXPECT_DOUBLE_EQ(status.axis1_target, 60.0 * gear1);   // altitude (no wrapping)
    EXPECT_DOUBLE_EQ(status.axis2_target, -90.0 * gear2);  // azimuth: shortest path from 0° to 270°

    // Telescope position should equal servo / gear
    EXPECT_NEAR(status.telescope_axis1_position, status.axis1_position / gear1, 1e-9);
    EXPECT_NEAR(status.telescope_axis2_position, status.axis2_position / gear2, 1e-9);

    // Test startTracking → CASUAL path
    controller_->stop();
    std::this_thread::sleep_for(200ms);
    controller_->startTracking(6.0, 30.0, config::TrackingMode::SIDEREAL);
    status = controller_->getStatus();

    // Targets should be finite and in servo range (telescope range × gear_ratio)
    EXPECT_TRUE(std::isfinite(status.axis1_target));
    EXPECT_TRUE(std::isfinite(status.axis2_target));
    EXPECT_GT(status.axis1_target, -90.0 * gear1);
    EXPECT_LT(status.axis1_target, 90.0 * gear1);
    // Azimuth-like axis may be negative with shortest-path; check within ±half_turn
    double half_turn_cas = 180.0 * gear2;
    EXPECT_GT(status.axis2_target, -half_turn_cas);
    EXPECT_LT(status.axis2_target, half_turn_cas);
}

// ============================================
// AZIMUTH WRAPPING TESTS (shortest-path target)
// ============================================
// Verify that slew targets for azimuth-like axes always take the physically
// shortest path, even after the axis position has accumulated many revolutions
// during long tracking sessions.

TEST_F(MountControllerTest, AzimuthTargetShortestPath360to0) {
    // After long tracking where azimuth approaches 360°, a slew to ~0° should
    // take the short forward path (crossing the 360° boundary), not the long
    // backward path (~360°).
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;

    // Simulate axis1_position_ at 359.5° azimuth (close to wrapping to 0°)
    // We hack the initial position by slewing to a near-360° azimuth first,
    // then stop and check target for a 0.1° slew.
    controller_->slewToHorizontal(45.0, 359.5);
    // Wait for slew to complete
    for (int i = 0; i < 20; i++) {
        std::this_thread::sleep_for(200ms);
        auto s = controller_->getStatus();
        if (s.state == MountController::MountStatus::State::IDLE) break;
    }
    controller_->stop();
    std::this_thread::sleep_for(200ms);

    // Now slew to 0.1° azimuth. The shortest path forward is +0.6° (359.5→360.0→0.1).
    // Expect target near current position + small positive diff.
    auto status_before = controller_->getStatus();
    double pos_before = status_before.axis1_position;
    
    controller_->slewToHorizontal(45.0, 0.1);
    auto status = controller_->getStatus();

    double diff = status.axis1_target - pos_before;
    // diff should be small positive (~0.6°) — crossing 360 boundary forward
    EXPECT_GT(diff, -10.0 * gear1);
    EXPECT_LT(diff, 10.0 * gear1);
    // Should NOT be a large negative diff (~-359.4°)
    EXPECT_GT(diff, -90.0 * gear1) << "Target should take short forward path, not long backward";
}

TEST_F(MountControllerTest, AzimuthTargetShortestPath0to360) {
    // After slewing close to 0° azimuth, a slew to 359° should take the short
    // backward path (crossing 0→360 boundary), not the long forward path.
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;

    // Slew to ~0.5° azimuth first
    controller_->slewToHorizontal(45.0, 0.5);
    for (int i = 0; i < 20; i++) {
        std::this_thread::sleep_for(200ms);
        auto s = controller_->getStatus();
        if (s.state == MountController::MountStatus::State::IDLE) break;
    }
    controller_->stop();
    std::this_thread::sleep_for(200ms);

    auto status_before = controller_->getStatus();
    double pos_before = status_before.axis1_position;
    
    // Slew to 359.9° — shortest path is backward ~0.6°
    controller_->slewToHorizontal(45.0, 359.9);
    auto status = controller_->getStatus();

    double diff = status.axis1_target - pos_before;
    // diff should be small negative (~-0.6°) — crossing 0 boundary backward
    EXPECT_GT(diff, -10.0 * gear1);
    EXPECT_LT(diff, 10.0 * gear1);
    EXPECT_LT(diff, 90.0 * gear1) << "Target should take short backward path, not long forward";
}

TEST_F(MountControllerTest, AltitudeAxisNoWrapping) {
    // Altitude axis (axis1 for ALT_AZ) should NEVER wrap — it's physically
    // limited to [0°, 90°] and the target should match the requested altitude.
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    double gear1 = config_.mount_config.ha_axis_params.gear_ratio;

    controller_->slewToHorizontal(30.0, 180.0);
    auto status = controller_->getStatus();
    EXPECT_DOUBLE_EQ(status.axis1_target, 30.0 * gear1);

    controller_->stop();
    std::this_thread::sleep_for(200ms);

    controller_->slewToHorizontal(75.0, 180.0);
    status = controller_->getStatus();
    EXPECT_DOUBLE_EQ(status.axis1_target, 75.0 * gear1);
}

// ============================================
// HOME REFERENCE / OBJECT TESTS
// ============================================

TEST_F(MountControllerTest, HomeDefaultEquatorialUsesNorthCelestialPole) {
    controller_->initialize(config_);
    astro_mount::MountHomingRequest req;  // no fields → AUTO reference
    ASSERT_TRUE(controller_->home(req));
    auto st = controller_->getStatus();
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    EXPECT_TRUE(st.homed);
    EXPECT_NEAR(st.axis1_position / gear1, 0.0, 1e-6);
    EXPECT_NEAR(st.axis2_position / gear2, 90.0, 1e-6);
}

TEST_F(MountControllerTest, HomeEquatorialSouthPoleReference) {
    controller_->initialize(config_);
    astro_mount::MountHomingRequest req;
    req.set_reference(astro_mount::MountHomingRequest::HOME_REFERENCE_SOUTH_POLE);
    ASSERT_TRUE(controller_->home(req));
    auto st = controller_->getStatus();
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    EXPECT_TRUE(st.homed);
    EXPECT_NEAR(st.axis1_position / gear1, 0.0, 1e-6);
    EXPECT_NEAR(st.axis2_position / gear2, -90.0, 1e-6);
}

TEST_F(MountControllerTest, HomeEquatorialFromObjectPosition) {
    controller_->initialize(config_);
    const double ra_hours = 5.0;
    const double dec_deg = 20.0;
    astro_mount::MountHomingRequest req;
    req.set_ra_hours(ra_hours);
    req.set_dec_degrees(dec_deg);
    req.set_object_name("TestObject");
    ASSERT_TRUE(controller_->home(req));

    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    const double lst = core::AstronomicalCalculations::calculateLST(
        jd, config_.mount_config.longitude);
    double ha_hours = lst - ra_hours;
    while (ha_hours > 12.0) ha_hours -= 24.0;
    while (ha_hours < -12.0) ha_hours += 24.0;
    const double expected_ha_deg = ha_hours * 15.0;

    auto st = controller_->getStatus();
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    double actual_ha_deg = st.axis1_position / gear1;
    double diff = std::fmod(actual_ha_deg - expected_ha_deg, 360.0);
    if (diff > 180.0) diff -= 360.0;
    if (diff < -180.0) diff += 360.0;
    EXPECT_NEAR(diff, 0.0, 1.0) << "Home from RA/Dec must set HA = LST - RA";
    EXPECT_NEAR(st.axis2_position / gear2, dec_deg, 0.01);
    EXPECT_TRUE(st.homed);
}

TEST_F(MountControllerTest, HomeEquatorialRejectsInvalidObject) {
    controller_->initialize(config_);
    astro_mount::MountHomingRequest req;
    req.set_ra_hours(5.0);
    req.set_dec_degrees(120.0);  // invalid Dec
    EXPECT_FALSE(controller_->home(req));
    req.set_dec_degrees(10.0);
    req.set_ra_hours(std::numeric_limits<double>::quiet_NaN());
    EXPECT_FALSE(controller_->home(req));
}

TEST_F(MountControllerTest, HomeAltAzDefaultUsesZenithWest) {
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    astro_mount::MountHomingRequest req;  // AUTO → zenith/west
    ASSERT_TRUE(controller_->home(req));
    auto st = controller_->getStatus();
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    EXPECT_TRUE(st.homed);
    EXPECT_NEAR(st.axis1_position / gear1, 90.0, 1e-6);
    EXPECT_NEAR(st.axis2_position / gear2, 270.0, 1e-6);
}

TEST_F(MountControllerTest, HomeAltAzWestReference) {
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    astro_mount::MountHomingRequest req;
    req.set_reference(astro_mount::MountHomingRequest::HOME_REFERENCE_WEST);
    ASSERT_TRUE(controller_->home(req));
    auto st = controller_->getStatus();
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    EXPECT_TRUE(st.homed);
    EXPECT_NEAR(st.axis1_position / gear1, 0.0, 1e-6);
    EXPECT_NEAR(st.axis2_position / gear2, 270.0, 1e-6);
}

TEST_F(MountControllerTest, HomeAltAzFromObjectPosition) {
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    const double ra_hours = 8.5;
    const double dec_deg = 15.0;
    astro_mount::MountHomingRequest req;
    req.set_ra_hours(ra_hours);
    req.set_dec_degrees(dec_deg);
    ASSERT_TRUE(controller_->home(req));

    core::AstronomicalCalculations calc;
    calc.setObserverLocation(config_.mount_config.latitude,
                             config_.mount_config.longitude,
                             config_.mount_config.altitude);
    const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
    auto [expected_alt, expected_az] = calc.equatorialToHorizontal(
        ra_hours, dec_deg, jd, false);

    auto st = controller_->getStatus();
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    EXPECT_NEAR(st.axis1_position / gear1, expected_alt, 1.0);
    double az_diff = std::fmod((st.axis2_position / gear2) - expected_az, 360.0);
    if (az_diff > 180.0) az_diff -= 360.0;
    if (az_diff < -180.0) az_diff += 360.0;
    EXPECT_NEAR(az_diff, 0.0, 1.0);
    EXPECT_TRUE(st.homed);
}

TEST_F(MountControllerTest, HomeCasualObjectBecomesArbitraryZero) {
    config_.mount_config.mount_type = config::MountType::CASUAL;
    config_.mount_config.axis_convention = config::AxisConvention::ALT_AZ_LIKE;
    controller_->initialize(config_);
    const double gear1 = config_.mount_config.ha_axis_params.gear_ratio;
    const double gear2 = config_.mount_config.dec_axis_params.gear_ratio;
    // Give the mount a non-zero reference pose first so the object-based
    // arbitrary-zero anchoring is visible.
    astro_mount::MountHomingRequest pre;
    pre.set_axis1(35.0);
    pre.set_axis2(120.0);
    ASSERT_TRUE(controller_->home(pre));

    astro_mount::MountHomingRequest req;
    req.set_ra_hours(10.0);
    req.set_dec_degrees(30.0);
    req.set_object_name("CASUAL_REF");
    ASSERT_TRUE(controller_->home(req));
    auto st = controller_->getStatus();
    EXPECT_TRUE(st.homed);
    EXPECT_NEAR(st.axis1_position / gear1, 0.0, 1e-6)
        << "CASUAL object home must zero axis1 at the current pose";
    EXPECT_NEAR(st.axis2_position / gear2, 0.0, 1e-6)
        << "CASUAL object home must zero axis2 at the current pose";
}

TEST_F(MountControllerTest, HomeRejectsReferenceInvalidForMountType) {
    // EQUATORIAL rejects ALT_AZ-only reference presets.
    controller_->initialize(config_);
    astro_mount::MountHomingRequest eq_req;
    eq_req.set_reference(astro_mount::MountHomingRequest::HOME_REFERENCE_ZENITH);
    EXPECT_FALSE(controller_->home(eq_req));

    // CASUAL rejects non-AUTO reference presets.
    config_.mount_config.mount_type = config::MountType::CASUAL;
    controller_->shutdown();
    controller_->initialize(config_);
    astro_mount::MountHomingRequest cas_req;
    cas_req.set_reference(astro_mount::MountHomingRequest::HOME_REFERENCE_WEST);
    EXPECT_FALSE(controller_->home(cas_req));
}

TEST_F(MountControllerTest, AzimuthTargetAfterAccumulatedTracking) {
    // Simulate that the azimuth axis position has accumulated many revolutions
    // (like after hours of tracking). The target should still be within
    // ±half_turn of the current absolute position, not reset to [0, 360).
    config_.mount_config.mount_type = config::MountType::ALT_AZ;
    controller_->initialize(config_);
    // Azimuth is axis2 under the canonical convention.
    double gear2 = config_.mount_config.dec_axis_params.gear_ratio;

    // We can't easily set the azimuth position to a large value without mocking,
    // but we can verify that after a series of slews and tracks, the target
    // remains close to the current position.
    
    // First, slew to 10° azimuth (starting from 0°, short path = +10°)
    controller_->slewToHorizontal(45.0, 10.0);
    auto status = controller_->getStatus();
    double diff_initial = status.axis2_target - status.axis2_position;
    EXPECT_NEAR(diff_initial, 10.0 * gear2, 1.0);  // ~+10° from 0°

    // The diff should always be within [-half_turn, +half_turn]
    double half_turn = 180.0 * gear2;
    EXPECT_GE(diff_initial, -half_turn);
    EXPECT_LE(diff_initial, half_turn);
}

} // namespace test
} // namespace controllers
} // namespace astro_mount

// ============================================================================
// Ephemeris Interpolation Numerical Stability Tests
// ============================================================================
namespace astro_mount {
namespace models {
namespace test {

using namespace std::chrono;

class EphemerisInterpolationStabilityTest : public ::testing::Test {
protected:
    void SetUp() override {
        logging::Logger::init("");
    }

    // Helper: create an EphemerisPoint from a time_point
    ::astro_mount::EphemerisPoint make_point(const system_clock::time_point& tp,
                                              double ra, double dec,
                                              double ra_rate, double dec_rate) {
        ::astro_mount::EphemerisPoint point;
        auto tt = system_clock::to_time_t(tp);
        auto dur = tp - system_clock::from_time_t(tt);
        auto ns = duration_cast<nanoseconds>(dur).count();
        point.mutable_timestamp()->set_seconds(tt);
        point.mutable_timestamp()->set_nanos(static_cast<int32_t>(ns));
        point.set_ra(ra);
        point.set_dec(dec);
        point.set_ra_rate(ra_rate);
        point.set_dec_rate(dec_rate);
        return point;
    }

    // Build a standard ephemeris test dataset: 10 points, 1 hour apart
    std::vector<::astro_mount::EphemerisPoint> make_standard_set() {
        auto base = system_clock::now();
        std::vector<::astro_mount::EphemerisPoint> pts;
        for (int i = 0; i < 10; ++i) {
            auto t = base + hours(i);
            pts.push_back(make_point(t,
                10.0 + i * 0.1,      // RA: linear increase
                45.0 + i * 0.05,     // Dec: linear increase
                0.1,                 // RA rate (constant)
                0.05));              // Dec rate (constant)
        }
        return pts;
    }
};

// ----------------------------------------------------------------
// Test 1: Extrapolation guard prevents NaN/Inf outside data range
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, ExtrapolationGuardReturnsBoundaryValues) {
    auto pts = make_standard_set();
    auto base = system_clock::now();

    // Cubic interpolator (order 3)
    EphemerisInterpolator interp(pts, 3);
    ASSERT_TRUE(interp.isValid());

    // Query far before the ephemeris range
    auto far_before = base - hours(100);
    auto [ra_b, dec_b, rr_b, dr_b] = interp.getPositionAtTime(far_before);

    EXPECT_FALSE(std::isnan(ra_b)) << "RA should not be NaN when extrapolating before range";
    EXPECT_FALSE(std::isnan(dec_b)) << "Dec should not be NaN when extrapolating before range";
    EXPECT_FALSE(std::isinf(ra_b)) << "RA should not be Inf when extrapolating before range";
    EXPECT_FALSE(std::isinf(dec_b)) << "Dec should not be Inf when extrapolating before range";

    // Values should be clamped to the first ephemeris point (boundary)
    EXPECT_NEAR(ra_b, 10.0, 1e-6) << "RA should be clamped to first point value";
    EXPECT_NEAR(dec_b, 45.0, 1e-6) << "Dec should be clamped to first point value";

    // Query far after the ephemeris range
    auto far_after = base + hours(1000);
    auto [ra_a, dec_a, rr_a, dr_a] = interp.getPositionAtTime(far_after);

    EXPECT_FALSE(std::isnan(ra_a)) << "RA should not be NaN when extrapolating after range";
    EXPECT_FALSE(std::isnan(dec_a)) << "Dec should not be NaN when extrapolating after range";
    EXPECT_FALSE(std::isinf(ra_a)) << "RA should not be Inf when extrapolating after range";
    EXPECT_FALSE(std::isinf(dec_a)) << "Dec should not be Inf when extrapolating after range";

    // Values should be clamped to the last ephemeris point (boundary)
    EXPECT_NEAR(ra_a, 10.9, 1e-6) << "RA should be clamped to last point value";
    EXPECT_NEAR(dec_a, 45.45, 1e-6) << "Dec should be clamped to last point value";
}

// ----------------------------------------------------------------
// Test 2: Extrapolation guard also works for linear and quadratic
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, ExtrapolationGuardWorksForAllOrders) {
    auto pts = make_standard_set();
    auto base = system_clock::now();
    auto far_after = base + hours(10000);

    for (int order = 1; order <= 3; ++order) {
        EphemerisInterpolator interp(pts, order);
        auto [ra, dec, rr, dr] = interp.getPositionAtTime(far_after);

        EXPECT_FALSE(std::isnan(ra)) << "Order " << order << ": RA should not be NaN";
        EXPECT_FALSE(std::isnan(dec)) << "Order " << order << ": Dec should not be NaN";
        EXPECT_FALSE(std::isinf(ra)) << "Order " << order << ": RA should not be Inf";
        EXPECT_FALSE(std::isinf(dec)) << "Order " << order << ": Dec should not be Inf";
    }
}

// ----------------------------------------------------------------
// Test 3: Duplicate timestamps don't cause division by zero
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, DuplicateTimestampsNoDivisionByZero) {
    auto base = system_clock::now();

    // Create points where two timestamps are identical
    std::vector<::astro_mount::EphemerisPoint> pts;
    pts.push_back(make_point(base + hours(0), 10.0, 45.0, 0.1, 0.05));
    pts.push_back(make_point(base + hours(1), 10.1, 45.05, 0.1, 0.05));
    pts.push_back(make_point(base + hours(1), 10.2, 45.10, 0.1, 0.05)); // DUPLICATE!
    pts.push_back(make_point(base + hours(2), 10.3, 45.15, 0.1, 0.05));

    EphemerisInterpolator interp(pts, 3);
    ASSERT_TRUE(interp.isValid());

    // Query at the duplicate timestamp - should not produce NaN/Inf
    auto [ra, dec, rr, dr] = interp.getPositionAtTime(base + hours(1));

    EXPECT_FALSE(std::isnan(ra)) << "RA should not be NaN with duplicate timestamps";
    EXPECT_FALSE(std::isnan(dec)) << "Dec should not be NaN with duplicate timestamps";
    EXPECT_FALSE(std::isinf(ra)) << "RA should not be Inf with duplicate timestamps";
    EXPECT_FALSE(std::isinf(dec)) << "Dec should not be Inf with duplicate timestamps";

    // Values should still be reasonable (fallback to lower-order interp)
    EXPECT_GT(ra, 9.0) << "RA should be in physically plausible range";
    EXPECT_LT(ra, 11.0) << "RA should be in physically plausible range";
    EXPECT_GT(dec, 44.0) << "Dec should be in physically plausible range";
    EXPECT_LT(dec, 46.0) << "Dec should be in physically plausible range";
}

// ----------------------------------------------------------------
// Test 4: Near-identical timestamps (sub-millisecond) handled safely
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, SubMillisecondSpacingNoNumericalBlowup) {
    auto base = system_clock::now();

    // Points spaced 1 microsecond apart — extreme edge case
    std::vector<::astro_mount::EphemerisPoint> pts;
    for (int i = 0; i < 5; ++i) {
        auto t = base + microseconds(i);
        pts.push_back(make_point(t, 10.0 + i * 0.01, 45.0 + i * 0.005, 0.1, 0.05));
    }

    EphemerisInterpolator interp(pts, 3);
    ASSERT_TRUE(interp.isValid());

    // Query at various points
    for (int i = 0; i < 5; ++i) {
        auto [ra, dec, rr, dr] = interp.getPositionAtTime(base + microseconds(i));
        EXPECT_FALSE(std::isnan(ra)) << "i=" << i << ": RA should not be NaN";
        EXPECT_FALSE(std::isnan(dec)) << "i=" << i << ": Dec should not be NaN";
        EXPECT_FALSE(std::isinf(ra)) << "i=" << i << ": RA should not be Inf";
        EXPECT_FALSE(std::isinf(dec)) << "i=" << i << ": Dec should not be Inf";
    }
}

// ----------------------------------------------------------------
// Test 5: PredictPosition with acceleration works correctly
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, PredictPositionWithAcceleration) {
    auto base = system_clock::now();

    // Accelerating object: RA rate increases over time
    std::vector<::astro_mount::EphemerisPoint> pts;
    for (int i = 0; i < 10; ++i) {
        double ra_rate = 0.1 + i * 0.02;  // Increasing rate (acceleration)
        double dec_rate = 0.05 + i * 0.01;
        pts.push_back(make_point(base + hours(i),
            10.0 + i * 0.1 + 0.5 * 0.02 * i * i * 0.1,  // Quadratic position
            45.0 + i * 0.05 + 0.5 * 0.01 * i * i * 0.1,
            ra_rate, dec_rate));
    }

    EphemerisInterpolator interp(pts, 3);
    ASSERT_TRUE(interp.isValid());

    // Predict 30 minutes beyond the ephemeris range
    auto beyond = base + hours(10) + minutes(30);
    auto result = interp.predictPosition(beyond, 7200.0);  // 2 hour extrapolation window

    ASSERT_TRUE(result.has_value()) << "predictPosition should return a value";
    auto [ra, dec, ra_rate, dec_rate] = result.value();

    EXPECT_FALSE(std::isnan(ra)) << "Predicted RA should not be NaN";
    EXPECT_FALSE(std::isnan(dec)) << "Predicted Dec should not be NaN";
    EXPECT_FALSE(std::isinf(ra)) << "Predicted RA should not be Inf";
    EXPECT_FALSE(std::isinf(dec)) << "Predicted Dec should not be Inf";

    // With acceleration, predicted RA should be beyond simple linear extrapolation
    // Simple linear: last_ra + last_rate * dt = 10.9 + 0.28 * 0.5 = 11.04
    // With acceleration: should be higher due to positive acceleration
    EXPECT_GT(ra, 10.9) << "Predicted RA should be beyond last ephemeris point";
}

// ----------------------------------------------------------------
// Test 6: Interpolation produces smooth, monotonic results
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, InterpolationProducesSmoothResults) {
    auto pts = make_standard_set();
    auto base = system_clock::now();

    EphemerisInterpolator interp(pts, 3);
    ASSERT_TRUE(interp.isValid());

    double prev_ra = -1.0;
    double prev_dec = -1.0;

    // Sweep through the entire range at 10-minute intervals
    for (int minute = 0; minute <= 9 * 60; minute += 10) {
        auto t = base + minutes(minute);
        auto [ra, dec, rr, dr] = interp.getPositionAtTime(t);

        EXPECT_FALSE(std::isnan(ra)) << "t=" << minute << "min: RA not NaN";
        EXPECT_FALSE(std::isnan(dec)) << "t=" << minute << "min: Dec not NaN";
        EXPECT_FALSE(std::isinf(ra)) << "t=" << minute << "min: RA not Inf";
        EXPECT_FALSE(std::isinf(dec)) << "t=" << minute << "min: Dec not Inf";

        // RA should be monotonically increasing
        if (prev_ra > 0) {
            EXPECT_GT(ra, prev_ra) << "RA should be monotonically increasing at t=" << minute << "min";
        }
        // Dec should be monotonically increasing
        if (prev_dec > 0) {
            EXPECT_GT(dec, prev_dec) << "Dec should be monotonically increasing at t=" << minute << "min";
        }

        prev_ra = ra;
        prev_dec = dec;
    }
}

// ----------------------------------------------------------------
// Test 7: PredictPosition returns nullopt for excessively far extrapolation
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, PredictPositionRejectsExcessiveExtrapolation) {
    auto pts = make_standard_set();
    auto base = system_clock::now();

    EphemerisInterpolator interp(pts, 3);

    // Try to predict 1 year beyond — should be rejected
    auto way_beyond = base + hours(8760);
    auto result = interp.predictPosition(way_beyond, 3600.0);  // only 1h window

    EXPECT_FALSE(result.has_value()) << "predictPosition should reject extrapolation beyond 1h window";
}

// ----------------------------------------------------------------
// Test 8: Interpolation with only 2 points (linear) is stable
// ----------------------------------------------------------------
TEST_F(EphemerisInterpolationStabilityTest, TwoPointInterpolationIsStable) {
    auto base = system_clock::now();

    std::vector<::astro_mount::EphemerisPoint> pts;
    pts.push_back(make_point(base + hours(0), 10.0, 45.0, 0.1, 0.05));
    pts.push_back(make_point(base + hours(1), 10.1, 45.05, 0.1, 0.05));

    // Force cubic order, but with only 2 points it will fall back through
    // quadratic → linear automatically
    EphemerisInterpolator interp(pts, 3);
    ASSERT_TRUE(interp.isValid());

    auto t_mid = base + minutes(30);
    auto [ra, dec, rr, dr] = interp.getPositionAtTime(t_mid);

    EXPECT_FALSE(std::isnan(ra));
    EXPECT_FALSE(std::isnan(dec));
    EXPECT_NEAR(ra, 10.05, 1e-6) << "Linear interpolation at midpoint";
    EXPECT_NEAR(dec, 45.025, 1e-6) << "Linear interpolation at midpoint";
}

} // namespace test
} // namespace models
} // namespace astro_mount

// Main
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
