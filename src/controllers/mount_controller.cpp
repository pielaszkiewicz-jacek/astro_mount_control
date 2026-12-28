#include "controllers/mount_controller.h"
#include "controllers/lx200_server.h"
#include "core/astronomical_calculations.h"
#include "core/mount_coordinates.h"
#include "core/mount_kinematics.h"
#include "hal/hal_interface.h"
#include "hal/hal_config.h"
#include "hal/hal_factory.h"
#include "hal/safety_monitor.h"
#include "hal/sensor_interface.h"
#include "models/ephemeris_tracker.h"
#include "models/tpoint_model.h"
#include "proto/mount_controller.pb.h"
#include "logging/logger.h"
#include "logging/tracking_csv_logger.h"
#include <google/protobuf/util/time_util.h>
#include <chrono>
#include <ctime>
#include <thread>
#include <mutex>
#include <sstream>
#include <iomanip>
#include <fstream>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <Eigen/Dense>
#include <shared_mutex>
#include "hal/gamepad_hal/gamepad_input_evdev.h"
#include "utils/realtime.h"

namespace astro_mount {
namespace controllers {

using json = nlohmann::json;
using google::protobuf::util::TimeUtil;

/// Lightweight 4-state Kalman filter for smoothing axis positions in the tracking loop.
/// State vector: [pos1, pos2, rate1, rate2]^T
///   - pos1: axis1 position (degrees)
///   - pos2: axis2 position (degrees)
///   - rate1: axis1 velocity (deg/s)
///   - rate2: axis2 velocity (deg/s)
///
/// Measurement: [pos1, pos2]^T  — the accumulated position from the tracking loop.
/// The filter blends the kinematic prediction (pos += rate * dt) with the measured
/// position, attenuating encoder noise while maintaining low-latency response.
struct PositionKalmanFilter {
    Eigen::Vector4d x;   // State: [pos1, pos2, rate1, rate2]
    Eigen::Matrix4d P;   // Estimate covariance
    Eigen::Matrix4d Q;   // Process noise covariance
    Eigen::Matrix2d R;   // Measurement noise covariance
    bool initialized{false};

    PositionKalmanFilter() {
        x.setZero();
        P.setIdentity();
        Q.setIdentity();
        R.setIdentity();
    }

    /// Initialize with first position measurement and zero rates.
    void init(double pos1, double pos2, double process_noise, double measurement_noise) {
        x(0) = pos1;
        x(1) = pos2;
        x(2) = 0.0;  // rate1 — will be set by tracking rate
        x(3) = 0.0;  // rate2

        P.setIdentity();
        P *= 10.0;  // High initial uncertainty

        // Guard against NaN or near-zero noise values that would cause
        // the innovation covariance S = H*P*H^T + R to become singular,
        // producing NaN in the Kalman gain computation.
        double pn = std::isfinite(process_noise) ? std::abs(process_noise) : 0.001;
        double mn = std::isfinite(measurement_noise) ? std::abs(measurement_noise) : 0.001;
        if (pn < 1e-12) pn = 0.001;
        if (mn < 1e-12) mn = 0.001;

        // Process noise: position noise scales with dt², rate noise is constant
        // These are the BASE per-second values; predict() scales by dt
        double pq = pn * pn;
        Q(0,0) = pq;  Q(1,1) = pq;
        Q(2,2) = pq;  Q(3,3) = pq;

        // Measurement noise: uncertainty in the accumulated position
        double mr = mn * mn;
        R(0,0) = mr;  R(1,1) = mr;

        initialized = true;
    }

    /// Predict state forward by dt seconds using the state's own velocity estimates.
    void predict(double dt) {
        if (!initialized || dt <= 0.0) return;

        // State transition: pos += rate * dt, rate unchanged
        Eigen::Matrix4d F = Eigen::Matrix4d::Identity();
        F(0,2) = dt;
        F(1,3) = dt;

        // Predict state
        x = F * x;

        // Predict covariance: P = F * P * F^T + Q_scaled
        Eigen::Matrix4d Q_scaled = Q;
        Q_scaled(0,0) *= dt * dt;  Q_scaled(1,1) *= dt * dt;
        Q_scaled(2,2) *= dt;       Q_scaled(3,3) *= dt;
        P = F * P * F.transpose() + Q_scaled;
    }

    /// Update state with a position measurement [pos1, pos2].
    void update(double pos1, double pos2) {
        if (!initialized) return;

        // Measurement vector
        Eigen::Vector2d z(pos1, pos2);

        // Measurement matrix H: maps state to measurement space
        Eigen::Matrix<double, 2, 4> H;
        H << 1, 0, 0, 0,
             0, 1, 0, 0;

        // Innovation (residual): y = z - H * x
        Eigen::Vector2d y = z - H * x;

        // Innovation covariance: S = H * P * H^T + R
        Eigen::Matrix2d S = H * P * H.transpose() + R;

        // Kalman gain: K = P * H^T * S^{-1}
        Eigen::Matrix<double, 4, 2> K = P * H.transpose() * S.inverse();

        // Update state: x = x + K * y
        x = x + K * y;

        // Update covariance using Joseph stabilized form:
        //   P = (I - K*H) * P * (I - K*H)^T + K * R * K^T
        //
        // This is analytically equivalent to the standard (I-KH)P update when K is the
        // optimal Kalman gain, but remains symmetric positive-semidefinite even when K is
        // suboptimal (e.g., numerical rounding, non-linear models). The standard form
        // (I-KH)P can produce asymmetric or negative eigenvalues from rounding errors
        // that destroy the positive-semidefinite constraint, leading to filter divergence.
        // The Joseph form adds the K*R*K^T term which guarantees P remains symmetric PSD.
        Eigen::Matrix4d I_KH = Eigen::Matrix4d::Identity() - K * H;
        P = I_KH * P * I_KH.transpose() + K * R * K.transpose();
    }

    /// Override the internal rate estimates with externally computed tracking rates.
    /// This is essential because the tracking loop computes accurate astronomical rates
    /// (sidereal/solar/lunar for EQUATORIAL, position-dependent for ALT-AZ/CASUAL),
    /// while the KF's own rate estimates (derived purely from position changes via
    /// Kalman gain) would lag behind, degrading prediction accuracy.
    /// Call this before predict() to inject the correct velocity into the state.
    void setRates(double rate1, double rate2) {
        if (!initialized) return;
        x(2) = rate1;
        x(3) = rate2;
    }

    /// Inject a guider correction as a deterministic position control input.
    /// The correction (servo degrees) shifts the filter's position state before
    /// the next measurement update, so the correction is applied in full as
    /// commanded motion rather than being attenuated as measurement noise by
    /// the Kalman gain.  Call after predict() and before update().
    void applyControlInput(double delta1, double delta2) {
        if (!initialized) return;
        x(0) += delta1;
        x(1) += delta2;
    }

    double pos1() const { return x(0); }
    double pos2() const { return x(1); }
    double rate1() const { return x(2); }
    double rate2() const { return x(3); }
};

// ============================================================
// config::MountOrientation member function implementations
// ============================================================

} // namespace controllers

namespace config {

bool config::MountOrientation::isValid() const {
    double sum_sq = quaternion[0] * quaternion[0] +
                    quaternion[1] * quaternion[1] +
                    quaternion[2] * quaternion[2] +
                    quaternion[3] * quaternion[3];
    return std::abs(sum_sq - 1.0) < 1e-6;
}

void config::MountOrientation::setFromAxisAngles(double axis1_altitude, double axis1_azimuth) {
    // Build orientation quaternion Q such that Q rotates from ENU {north, east, up}
    // to mount frame. Axis1 (altitude-like) points at (altitude, azimuth) in ENU.
    // Q * ENU_axis1 * Q_conj = (0, 0, 1) (mount zenith)
    //
    // ENU axis1 direction: (cos(alt)*cos(az), cos(alt)*sin(az), sin(alt))
    // Q_conj = quaternion_from_a_to_b((0,0,1), ENU_axis1)
    // Q = conjugate(Q_conj)
    
    double alt_rad = axis1_altitude * M_PI / 180.0;
    double az_rad = axis1_azimuth * M_PI / 180.0;
    
    double north = std::cos(alt_rad) * std::cos(az_rad);
    double east  = std::cos(alt_rad) * std::sin(az_rad);
    double up    = std::sin(alt_rad);
    
    // Q_conj: rotate (0,0,1) to ENU_axis1
    // v = (0,0,1) × (north, east, up) = (-east, north, 0)
    // s = 1 + (0,0,1)·(north, east, up) = 1 + up
    double vx = -east;
    double vy =  north;
    double vz = 0.0;
    double s  = 1.0 + up;
    
    double norm = std::sqrt(vx*vx + vy*vy + vz*vz + s*s);
    if (norm > 0.0) {
        // Q = conjugate(Q_conj): negate vector part, keep scalar
        quaternion[0] = -vx / norm;   // qx
        quaternion[1] = -vy / norm;   // qy
        quaternion[2] = -vz / norm;   // qz
        quaternion[3] =  s / norm;    // qw
    } else {
        // Zero rotation → identity
        quaternion = {{0.0, 0.0, 0.0, 1.0}};
    }
}

std::array<double, 9> config::MountOrientation::toRotationMatrix() const {
    // Convert unit quaternion [qx, qy, qz, qw] to 3×3 rotation matrix (row-major)
    double qx = quaternion[0];
    double qy = quaternion[1];
    double qz = quaternion[2];
    double qw = quaternion[3];
    
    double qx2 = qx * qx;
    double qy2 = qy * qy;
    double qz2 = qz * qz;
    
    return {{
        1.0 - 2.0 * (qy2 + qz2),  2.0 * (qx*qy - qz*qw),  2.0 * (qx*qz + qy*qw),
        2.0 * (qx*qy + qz*qw),    1.0 - 2.0 * (qx2 + qz2),  2.0 * (qy*qz - qx*qw),
        2.0 * (qx*qz - qy*qw),    2.0 * (qy*qz + qx*qw),  1.0 - 2.0 * (qx2 + qy2)
    }};
}

} // namespace config
namespace controllers {

namespace {

/// Result of the soft-limit evaluation (pure computation, unit-testable).
struct SoftLimitEvaluation {
    double distance_axis1{0.0};
    double distance_axis2{0.0};
    bool warning{false};
    bool deceleration{false};
    double rate_factor{1.0};
    std::string message;
};

/// Per-mount soft-limit policy (single source of truth for the {slewToEquatorial,
/// slewToHorizontal, startTracking, tracking-loop} checks).  Canonical axis
/// convention: axis1 = altitude(-like)/HA/Dec, axis2 = azimuth(-like)/Dec.
///   - axis1 is always subject to soft limits and is evaluated on the
///     UNWRAPPED, home-referenced telescope coordinate
///     (axis*_position_ / gear_ratio).  The HA axis must NOT be folded to
///     [-180°, 180°]: a ±270° range spans 540°, so folding would make the
///     distance to the hard stop jump by whole turns and the warning /
///     deceleration / hard-limit zones could never fire;
///   - axis2 is subject to soft limits only when it is NOT the periodic
///     azimuth-like axis (i.e. equatorial/unknown); azimuth wraps freely;
///   - equatorial axis2 (Dec) is folded to [-90°, 90°] before comparison.
struct SoftLimitPolicy {
    bool limit_axis2{true};
    bool fold_axis2{true};
};

inline SoftLimitPolicy softLimitPolicyFor(config::MountType type,
                                          config::AxisConvention axis_convention) {
    switch (type) {
        case config::MountType::ALT_AZ:
            return {false, false};
        case config::MountType::CASUAL:
            // CASUAL in EQUATORIAL_LIKE convention has axis1 = HA-like
            // (absolute, home-referenced, limited) and axis2 = Dec-like
            // (folded + limited) — the same policy as EQUATORIAL.  In
            // ALT_AZ_LIKE convention axis1 is altitude-like (limited) and
            // axis2 is the periodic azimuth-like axis.
            if (axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                return {true, true};
            }
            return {false, false};
        case config::MountType::EQUATORIAL:
        case config::MountType::UNKNOWN:
        default:
            return {true, true};
    }
}

/// Declination the Dec axis must read on the OTHER pier side for the same sky
/// declination, per config::SafetyConfig::meridian_flip_dec_mode:
///   "unchanged"  -> same reading (pier-agnostic Dec axis)
///   "negate"     -> negated reading (classic German equatorial: the Dec axis
///                   value changes sign when the tube moves to the other side)
///   "complement" -> 180° - reading (Dec measured from the celestial pole; pair
///                   it with soft_limit_axis2_min/max covering e.g. [-5, 185])
inline double flipDecAxisValue(double folded_dec, const std::string& mode) {
    if (mode == "negate") return -folded_dec;
    if (mode == "complement") return 180.0 - folded_dec;
    return folded_dec;
}

/// Fold a raw multi-turn Dec-like angle to [-90°, 90°].
inline double foldDecLike(double a) {
    a = std::fmod(a, 360.0);
    if (a > 180.0) a -= 360.0;
    else if (a < -180.0) a += 360.0;
    if (a > 90.0) a = 180.0 - a;
    else if (a < -90.0) a = -180.0 - a;
    return a;
}

/// Warn this many degrees before the axis1 winding stop.  With the default
/// ±360° budget this fires ~4 h of tracking before the stop, instead of the
/// 5° / ~20 min of the deceleration warning, leaving time to plan a flip.
constexpr double kWindingWarningMarginDegrees = 60.0;
/// Minimum interval between repeated winding warnings [seconds].
constexpr double kWindingWarningIntervalSeconds = 900.0;

/// Catch-up corrections during tracking must not command a full slew velocity.
/// Near the celestial pole a small RA/HA error can produce a large target jump,
/// and chasing it at max_slew_rate trips the drive's following error (observed
/// "drive fault ... vel=156700" near Dec≈89°).  Cap the corrective velocity at
/// this multiple of the configured max tracking rate.
constexpr double kCatchupVelocityFactor = 200.0;

/// Cable-wrap equivalent selection (preferLowWindingEquivalent): when the
/// shortest path to the target is this small (telescope degrees), the mount is
/// already essentially at the target (e.g. a re-issued Goto to fine-centre the
/// current object).  A whole-turn equivalent chosen only to reduce the winding
/// would then be a surprising full 360° rotation with no pointing benefit, so
/// the shortest-path equivalent is kept instead.
constexpr double kNearTargetKeepShortestPathDeg = 1.0;

/// Exact-stop corrective velocity [deg/s]: the peak velocity of a triangular
/// profile with equal accel/decel so the drive decelerates to a full stop
/// exactly at 'residual_deg'.  Commanding more than this (e.g. residual*2)
/// made the stepper overshoot the target and start a growing oscillation.
inline double exactStopVelocity(double residual_deg, double accel_deg_s2,
                                double max_vel_deg_s) {
    if (residual_deg <= 0.0 || accel_deg_s2 <= 0.0) return 0.0;
    constexpr double kSafety = 0.8;  // margin for speed-loop lag
    return std::min(max_vel_deg_s, kSafety * std::sqrt(accel_deg_s2 * residual_deg));
}

/// Return the periodic target 'raw' shifted to the equivalent nearest the
/// multi-turn reference position 'ref'.  Both the raw target and the reference
/// are normalized into [0, full_turn) before the delta is computed.  std::fmod
/// keeps the sign of its dividend, so comparing a raw target that may itself be
/// negative or multi-turn (telescope*gear − home_offset) against an
/// un-normalized reference produced a target exactly one full turn away from
/// the drive — the "single-revolution rotation after calibration" symptom.
inline double wrapShortestPath(double raw, double ref, double full_turn) {
    if (!(full_turn > 0.0)) return raw;
    double ref_mod = std::fmod(ref, full_turn);
    if (ref_mod < 0.0) ref_mod += full_turn;
    double raw_mod = std::fmod(raw, full_turn);
    if (raw_mod < 0.0) raw_mod += full_turn;
    double diff = raw_mod - ref_mod;
    if (diff > full_turn / 2.0) diff -= full_turn;
    else if (diff < -full_turn / 2.0) diff += full_turn;
    return ref + diff;
}

/// Retarget a periodic (HA-like) axis into its absolute soft limits.
///
/// 'target' is the shortest-path equivalent anchored to the current drive
/// position; 'anchored_delta' is (target − current) in the same units.  When
/// 'target' lies outside [min_v, max_v] but another whole-turn equivalent fits
/// inside the limits, the in-limit equivalent is returned.  Otherwise 'target'
/// is returned unchanged so the caller rejects the slew.
///
/// A whole-turn retarget is always safe for the cable: both the current
/// coordinate and the commanded target lie inside the configured winding
/// range, so the drive interpolates between two in-range coordinates and can
/// never over-wind past a stop.  The travel may be a long unwind (up to, but
/// not including, one full turn); this is required when the accumulated
/// multi-turn coordinate sits near one limit while the target's sky direction
/// is just across the wrap boundary.  Rejecting those moves (the previous
/// >270° policy) made auto-bootstrap/TPOINT calibration abort with "target
/// exceeds soft limits" once the star sequence had accumulated the HA
/// coordinate past ~±270°.
///
/// Using the anchor delta instead of re-reading the drive position makes the
/// decision independent of a possibly stale axis1_position_ snapshot.
///
/// Fixes the auto-bootstrap case where the star sequence leaves the HA drive at
/// +200.79° (≡ −159.21°): slewing to Polaris (HA ≈ +16°) anchors the nearest
/// equivalent at +376.1°, 16° beyond a ±360° cable-wrap limit, while the
/// in-limit equivalent +16.1° needs only a 184° move.  Commanding +376.1° would
/// exceed the limit; retargeting to +16.1° keeps the same sky direction and
/// stays within the allowed winding range.
inline double retargetPeriodicAxisWithinLimits(double target,
                                               double anchored_delta,
                                               double full_turn,
                                               double min_v, double max_v) {
    if (!(full_turn > 0.0)) return target;
    if (target >= min_v && target <= max_v) return target;

    // Only the two nearest whole-turn equivalents can beat the out-of-limit
    // candidate; a ±2-turn window also covers limits wider than ±360°.
    double best = target;
    double best_travel = std::numeric_limits<double>::infinity();
    bool found = false;
    for (int k = -2; k <= 2; ++k) {
        if (k == 0) continue;
        const double candidate = target + static_cast<double>(k) * full_turn;
        if (candidate < min_v || candidate > max_v) continue;
        const double travel = std::abs(anchored_delta + static_cast<double>(k) * full_turn);
        // Refuse multi-revolution spins: the anchored target is at most 180°
        // from the current coordinate, so a signed equivalent inside the limits
        // is always reachable in less than one full turn.  Anything at or above
        // a full turn means the candidate is not the "near" equivalent.
        if (travel >= full_turn) continue;
        if (!found || travel < best_travel) {
            best = candidate;
            best_travel = travel;
            found = true;
        }
    }
    return found ? best : target;
}

/// Cable-wrap-aware HA equivalent selection (P0-2).
///
/// The shortest-path equivalent (anchored to the current multi-turn coordinate)
/// can land near the winding stop even though the same sky direction is
/// reachable a whole turn away with far more cable headroom (observed
/// 2026-12-20: from 155.9° the target -27.7° was taken as +332.3°, leaving 27°
/// of budget instead of 332°, and the session died at the soft stop 2 h later).
///
/// Behaviour: keep the shortest-path equivalent as long as its |winding| is
/// within `max_winding` (the flip trigger budget).  Only when the shortest
/// path would exceed it, look among the in-limit whole-turn equivalents for the
/// one with the smallest |winding|; fall back to the shortest path when none
/// fits the budget (the caller's soft-limit checks still apply).
///
/// All values are TELESCOPE degrees (HA axis, periodic), `current` is the
/// current anchor coordinate and `[min_v, max_v]` are the soft limits.
inline double preferLowWindingEquivalent(double target, double current,
                                         double full_turn, double min_v, double max_v,
                                         double max_winding) {
    if (!(full_turn > 0.0)) return target;

    // 1) shortest path from the current coordinate (existing behaviour)
    double d = std::fmod(target - current, full_turn);
    if (d > full_turn / 2.0) d -= full_turn;
    else if (d < -full_turn / 2.0) d += full_turn;
    const double nearest = current + d;
    // The mount is already essentially at the target (a re-issued Goto to
    // precisely reach the current object).  Keep the shortest-path equivalent:
    // searching for a lower-winding whole-turn equivalent here would command a
    // full 360° rotation purely to rewind the cable, with no pointing gain.
    if (std::abs(d) <= kNearTargetKeepShortestPathDeg) return nearest;
    if (std::abs(nearest) <= max_winding) return nearest;
    if (nearest < min_v || nearest > max_v) return nearest;   // handled as out-of-limit

    // 2) the shortest path would eat the cable budget — search for a better
    //    in-limit equivalent with a smaller |winding|.  When the current
    //    coordinate is still INSIDE the budget, only accept a modest detour
    //    (at most 90° longer than the shortest path) so a normal slew is
    //    never redirected to a surprising near-full-turn move.  When the
    //    current coordinate is ALREADY past the budget (e.g. after a
    //    calibration star sequence accumulated HA beyond the flip trigger),
    //    the mount must unwind: allow the whole-turn equivalent so the axis
    //    unwinds on the same pier side instead of triggering an immediate
    //    meridian flip right after a minimal re-target.
    const double nearest_travel = std::abs(nearest - current);
    const bool already_over_budget = std::abs(current) > max_winding;
    double best = nearest;
    double best_abs = std::abs(nearest);
    for (int k = -2; k <= 2; ++k) {
        if (k == 0) continue;
        const double cand = target + static_cast<double>(k) * full_turn;
        if (cand < min_v || cand > max_v) continue;
        if (!already_over_budget &&
            std::abs(cand - current) > nearest_travel + full_turn / 4.0) continue;
        if (std::abs(cand) < best_abs) {
            best = cand;
            best_abs = std::abs(cand);
        }
    }
    return (best_abs <= max_winding) ? best : nearest;
}

/// Pure soft-limit computation.  Inputs are TELESCOPE (not servo) degrees.
/// axis1 must be the UNWRAPPED, home-referenced coordinate (HA/altitude):
/// folding it would hide the approach to a ±270° hard stop.  Only the
/// Dec-like axis2 is folded.  Azimuth-like axis2 reports +inf distance
/// (no limit).
SoftLimitEvaluation computeSoftLimits(double telescope_axis1,
                                      double telescope_axis2,
                                      const SoftLimitPolicy& policy,
                                      const config::SafetyConfig& safety) {
    // Non-finite positions must not produce spurious violations: report no
    // limit zone and let the caller's NaN guard handle the numerical error.
    if (!std::isfinite(telescope_axis1) || !std::isfinite(telescope_axis2)) {
        SoftLimitEvaluation result;
        result.distance_axis1 = std::numeric_limits<double>::infinity();
        result.distance_axis2 = std::numeric_limits<double>::infinity();
        result.rate_factor = 1.0;
        return result;
    }

    if (policy.fold_axis2) {
        telescope_axis2 = foldDecLike(telescope_axis2);
    }

    const double min1 = safety.soft_limit_axis1_min;
    const double max1 = safety.soft_limit_axis1_max;
    const double min2 = safety.soft_limit_axis2_min;
    const double max2 = safety.soft_limit_axis2_max;
    const double warning = safety.soft_limit_warning_degrees;
    const double decel = safety.soft_limit_deceleration_degrees;
    const double min_rate = safety.soft_limit_tracking_rate_factor;

    const double d1_min = telescope_axis1 - min1;
    const double d1_max = max1 - telescope_axis1;
    const double dist1 = std::min(d1_min, d1_max);

    // Axis2 (azimuth-like) is periodic and freely rotating for ALT_AZ/CASUAL, so
    // its configured limits do not apply: +inf keeps it out of every min()/test.
    const double dist2 = policy.limit_axis2
        ? std::min(telescope_axis2 - min2, max2 - telescope_axis2)
        : std::numeric_limits<double>::infinity();

    SoftLimitEvaluation result;
    result.distance_axis1 = dist1;
    result.distance_axis2 = dist2;

    if (dist1 < 0.0 || dist2 < 0.0) {
        result.warning = true;
        result.deceleration = true;
        result.rate_factor = min_rate;
        result.message = "Hard limit exceeded";
        return result;
    }

    const bool in_decel = (dist1 < decel) || (dist2 < decel);
    const bool in_warning = (dist1 < warning) || (dist2 < warning);

    result.warning = in_warning;
    result.deceleration = in_decel;

    if (in_warning || in_decel) {
        std::string msg;
        if (dist1 < warning) {
            msg += "Axis1: " + std::to_string(dist1) + "° to limit; ";
        }
        if (dist2 < warning) {
            msg += "Axis2: " + std::to_string(dist2) + "° to limit; ";
        }
        if (in_decel) msg += "DECELERATING";
        else msg += "WARNING";
        result.message = msg;
    }

    const double min_dist = std::min(dist1, dist2);
    if (min_dist <= 0.0) {
        result.rate_factor = min_rate;
    } else if (min_dist < decel) {
        result.rate_factor = min_rate + (1.0 - min_rate) * (min_dist / decel);
    } else {
        result.rate_factor = 1.0;
    }
    return result;
}

} // namespace

class MountController::Impl {
public:
    /// Command deferred to the controller-owned supervisor thread.
    struct DeferredRestart {
        double ra{0.0};
        double dec{0.0};
        config::TrackingMode mode{config::TrackingMode::SIDEREAL};
        double rate_ra{0.0};
        double rate_dec{0.0};
        uint64_t generation{0};
    };

    Impl() : state_{MountStatus::State::UNINITIALIZED},
             axis1_position_(0.0),
             axis2_position_(0.0),
             axis1_target_(0.0),
             axis2_target_(0.0),
             axis1_rate_(0.0),
             axis2_rate_(0.0),
             encoders_active_(false),
             guider_active_(false),
             tpoint_calibrated_(false),
             bootstrap_calibrated_(false),
             tracking_error_ra_(0.0),
             tracking_error_dec_(0.0),
             state_mutex_(new std::shared_mutex()),
             rate_mutex_(new std::shared_mutex()),
             env_mutex_(new std::shared_mutex()),
             thread_mutex_(new std::shared_mutex()),
             encoder_absolute_(false),
             bootstrap_mode_{config::BootstrapMode::BOOTSTRAP_MANUAL},
             env_temperature_(15.0),
             env_pressure_(1013.25),
             env_humidity_(0.5),
             last_field_rotation_time_(0.0),
             astro_calc_(std::make_unique<core::AstronomicalCalculations>()),
             tpoint_model_(std::make_unique<models::TPointModel>()),
             flip_start_time_{},
             error_message_(),
             config_file_path_() {}
    
    Impl(std::unique_ptr<hal::HALInterface> hal)
        : Impl() {
        hal_interface_ = std::move(hal);
    }
    
    ~Impl() {
        // Stop the deferred-command supervisor before any member it may touch
        // (mutexes, HAL, config) is destroyed.  shutdown() already does this in
        // the normal path; this is the last-resort guard for partially
        // constructed / test-only lifetimes.
        stopVelocityHistorySampler();
        stopSupervisor();
        tracking_csv_logger_.stop();
        stopLx200();
        stopGamepad();  // must join gamepad thread before destroying members
    }

    // ── Tracking/guiding CSV telemetry logger ───────────────────────────
    void configureTrackingCsvLogger() {
        tracking_csv_logger_.configure(config_.tracking_log_enabled,
                                       config_.tracking_log_directory,
                                       config_.tracking_log_interval_ms);
    }

    void startTrackingCsvLogger() {
        configureTrackingCsvLogger();
        tracking_csv_logger_.start([this]() { return makeTrackingCsvSample(); });
    }

    void setTrackingLogObject(const std::string& key, const std::string& name) {
        std::lock_guard<std::mutex> lock(tracking_log_object_mutex_);
        tracking_log_object_key_ = key;
        tracking_log_object_name_ = name;
    }

    static std::string makeTrackingTargetKey(double ra_hours, double dec_deg) {
        std::ostringstream oss;
        oss << "target_ra" << std::fixed << std::setprecision(4) << ra_hours
            << "_dec" << std::fixed << std::setprecision(3) << dec_deg;
        return oss.str();
    }

    logging::TrackingCsvSample makeTrackingCsvSample() {
        logging::TrackingCsvSample sample;
        const MountStatus st = getStatus();
        sample.tracking = st.tracking_active;
        sample.guiding = st.guider_active;
        // Include open-loop motion (slew / park / meridian flip) so the CSV
        // contains the actual axis motion when diagnosing slew speed.
        sample.slewing = (st.state == MountStatus::State::SLEWING ||
                          st.state == MountStatus::State::MERIDIAN_FLIP ||
                          st.state == MountStatus::State::PARKING);
        sample.mount_ra_hours = st.current_ra;
        sample.mount_dec_deg = st.current_dec;
        sample.telescope_axis1_deg = st.telescope_axis1_position;
        sample.telescope_axis2_deg = st.telescope_axis2_position;
        sample.servo_axis1_deg = st.axis1_position;
        sample.servo_axis2_deg = st.axis2_position;
        sample.target_ra_hours = st.tracking_target_ra;
        sample.target_dec_deg = st.tracking_target_dec;
        sample.commanded_rate_axis1_dps = st.axis1_rate;
        sample.commanded_rate_axis2_dps = st.axis2_rate;
        sample.actual_rate_axis1_dps = st.actual_axis1_rate;
        sample.actual_rate_axis2_dps = st.actual_axis2_rate;
        sample.tracking_error_ra_arcsec = st.tracking_error_ra;
        sample.tracking_error_dec_arcsec = st.tracking_error_dec;
        {
            std::lock_guard<std::mutex> lock(tracking_log_object_mutex_);
            sample.object_key = tracking_log_object_key_;
            sample.object_name = tracking_log_object_name_;
        }
        return sample;
    }

    // ── In-memory velocity history sampled from controller status ───────
    static constexpr int kDefaultVelocityHistoryMinutes = 10;
    static constexpr int kDefaultVelocityHistoryIntervalMs = 1000;

    void configureVelocityHistory() {
        std::lock_guard<std::mutex> lock(velocity_history_mutex_);
        int minutes = config_.velocity_history_duration_minutes;
        if (minutes <= 0) minutes = kDefaultVelocityHistoryMinutes;
        int interval_ms = config_.velocity_history_sample_interval_ms;
        if (interval_ms < 100) interval_ms = kDefaultVelocityHistoryIntervalMs;
        velocity_history_retention_minutes_ = minutes;
        velocity_history_sample_interval_ms_ = interval_ms;
        ++velocity_history_config_generation_;
        trimVelocityHistoryLocked(std::chrono::system_clock::now());
        velocity_history_cv_.notify_all();
    }

    void trimVelocityHistoryLocked(const std::chrono::system_clock::time_point& now) {
        if (velocity_history_retention_minutes_ <= 0) return;
        const auto cutoff =
            now - std::chrono::minutes(velocity_history_retention_minutes_);
        while (!velocity_history_.empty() &&
               velocity_history_.front().timestamp < cutoff) {
            velocity_history_.pop_front();
        }
        const int interval = std::max(100, velocity_history_sample_interval_ms_);
        const size_t max_samples =
            static_cast<size_t>(velocity_history_retention_minutes_) * 60ULL * 1000ULL /
                static_cast<size_t>(interval) + 4ULL;
        while (velocity_history_.size() > max_samples) {
            velocity_history_.pop_front();
        }
    }

    void startVelocityHistorySampler() {
        if (velocity_history_running_.exchange(true)) return;
        velocity_history_thread_ =
            std::thread([this]() { velocityHistoryLoop(); });
    }

    void stopVelocityHistorySampler() {
        if (!velocity_history_running_.exchange(false)) return;
        velocity_history_cv_.notify_all();
        if (velocity_history_thread_.joinable() &&
            velocity_history_thread_.get_id() != std::this_thread::get_id()) {
            velocity_history_thread_.join();
        }
    }

    void velocityHistoryLoop() {
        std::unique_lock<std::mutex> lock(velocity_history_mutex_);
        while (velocity_history_running_.load()) {
            const uint64_t generation = velocity_history_config_generation_;
            const int interval_ms = std::max(100, velocity_history_sample_interval_ms_);
            lock.unlock();

            const MountStatus st = getStatus();
            const auto now = std::chrono::system_clock::now();

            lock.lock();
            VelocityHistorySample sample;
            sample.timestamp = now;
            sample.actual_rate_axis1 = st.actual_axis1_rate;
            sample.actual_rate_axis2 = st.actual_axis2_rate;
            velocity_history_.push_back(sample);
            trimVelocityHistoryLocked(now);
            velocity_history_cv_.wait_for(
                lock, std::chrono::milliseconds(interval_ms),
                [this, generation]() {
                    return !velocity_history_running_.load() ||
                           velocity_history_config_generation_ != generation;
                });
        }
    }

    VelocityHistoryResult getVelocityHistory(
        const std::chrono::system_clock::time_point& start,
        const std::chrono::system_clock::time_point& end) const {
        VelocityHistoryResult result;
        std::lock_guard<std::mutex> lock(velocity_history_mutex_);
        result.retention_minutes = velocity_history_retention_minutes_;
        result.sample_interval_ms = velocity_history_sample_interval_ms_;
        const auto now = std::chrono::system_clock::now();
        result.window_end = now;
        result.window_start =
            now - std::chrono::minutes(std::max(1, result.retention_minutes));

        const bool have_start = start.time_since_epoch().count() > 0;
        const bool have_end = end.time_since_epoch().count() > 0;
        const auto effective_start =
            have_start ? std::max(start, result.window_start) : result.window_start;
        const auto effective_end = have_end ? std::min(end, now) : now;
        if (effective_end < effective_start) {
            return result;
        }
        for (const auto& sample : velocity_history_) {
            if (sample.timestamp < effective_start) continue;
            if (sample.timestamp > effective_end) break;
            result.samples.push_back(sample);
        }
        return result;
    }
    
    bool initialize(const ControllerConfig& config) {
        config_ = config;
        // Build/runtime marker: lets an operator confirm from the log that the
        // binary actually running contains the periodic HA soft-limit retarget
        // (a stale process/installed copy otherwise silently keeps rejecting
        // Polaris-style targets after a long auto-bootstrap tracking session).
        MOUNT_LOG_INFO("MountController: periodic HA soft-limit retarget active "
                       "(whole-turn equivalent inside the limits, travel < 360°)");
        // The Dec-axis convention after a flip is a property of the hardware and
        // is selected by meridian_flip_dec_mode.  "negate"/"complement" change
        // only the commanded FLIP target; the axis<->sky conversion used by the
        // readout (getStatus / INDI) is still pier-side agnostic, so the reported
        // RA/Dec after a flip must be verified against a plate solve.
        if (config_.safety_config.meridian_flip_dec_mode != "unchanged") {
            MOUNT_LOG_WARN("meridian_flip_dec_mode='{}': flip targets use the {} Dec "
                           "convention, but the RA/Dec readout is NOT pier-side aware yet — "
                           "verify the reported position after the first flip",
                           config_.safety_config.meridian_flip_dec_mode,
                           config_.safety_config.meridian_flip_dec_mode);
        }
        validateTrackingConfig();
        applyTimeScalesConfig();
        startSupervisor();
        // Initialize the runtime orientation from the configured quaternion so a
        // persisted CASUAL calibration (config mount.orientation_quaternion) is
        // actually applied on startup.  runBootstrapCalibration() and
        // SetMountOrientation() update this member at runtime; previously the
        // configured value was silently ignored until one of those ran.
        mount_orientation_ = config.mount_config.mount_orientation;
        hal_config_ = config.hal_config;
        state_ = MountStatus::State::IDLE;
        notifyStatusChanged();  // UNINITIALIZED → IDLE

        // --- Encoder type logic (plan §8.1) ---
        // For absolute encoders, read the actual physical position at startup.
        // For incremental encoders, start from (0,0).
        if (config_.mount_config.encoders_absolute) {
            if (hal_axis1_encoder_ && hal_axis2_encoder_) {
                auto enc1 = hal_axis1_encoder_->read();
                auto enc2 = hal_axis2_encoder_->read();
                axis1_position_ = enc1.position_deg;
                axis2_position_ = enc2.position_deg;
                encoder_absolute_ = true;
                MOUNT_LOG_INFO("Absolute encoders: init pos=({:.4f}°, {:.4f}°)",
                              axis1_position_, axis2_position_);
            } else {
                MOUNT_LOG_WARN("encoders_absolute=true but no encoder reader available; "
                              "falling back to (0,0)");
                axis1_position_ = 0.0;
                axis2_position_ = 0.0;
            }
        } else {
            // Incremental encoders — start from configured park position.
            // Using the park position as reference gives a sensible default
            // (e.g. NCP for equatorial: HA=0°, Dec=90°) that is immediately
            // visible in the status UI, rather than forcing the operator to
            // issue a move command just to see non-zero positions.
            // The bootstrap calibration (Wahba/SVD) will later determine the
            // rotation offset between the mount frame and the true horizontal frame,
            // which implicitly absorbs the unknown encoder zero offset.
            if (hal_config_.type == hal::HALType::MF7025V2 ||
                hal_config_.type == hal::HALType::SIMULATED) {
                // Authoritative HALs report the true absolute position via
                // refreshPositionsFromHAL().  Start at (0, 0) instead of the
                // park position so a Home "Set Reference" issued immediately
                // after start does not capture the park default (e.g. Dec=90°)
                // as the reference — which would offset the whole coordinate
                // frame by 90°.
                MOUNT_LOG_INFO("Authoritative HAL ({}): starting from (0, 0)",
                               static_cast<int>(hal_config_.type));
                axis1_position_ = 0.0;
                axis2_position_ = 0.0;
                raw_servo_axis1_position_ = 0.0;
                raw_servo_axis2_position_ = 0.0;
            } else {
                MOUNT_LOG_INFO("Incremental encoders: starting from park position ({:.4f}°, {:.4f}°)",
                               config_.safety_config.park_position_axis1, config_.safety_config.park_position_axis2);
                // Park positions are in telescope degrees; convert to servo degrees.
                axis1_position_ = config_.safety_config.park_position_axis1 * config_.mount_config.ha_axis_params.gear_ratio;
                axis2_position_ = config_.safety_config.park_position_axis2 * config_.mount_config.dec_axis_params.gear_ratio;
                // Also initialise raw servo positions so getStatus() reports
                // correct telescope positions from the start (status tab).
                raw_servo_axis1_position_ = axis1_position_;
                raw_servo_axis2_position_ = axis2_position_;
                MOUNT_LOG_INFO("Park init: axis1_pos={:.2f} axis2_pos={:.2f} raw_servo1={:.2f} raw_servo2={:.2f}",
                               axis1_position_, axis2_position_,
                               raw_servo_axis1_position_, raw_servo_axis2_position_);
            }
        }

        // Initialize position Kalman filter with config noise parameters.
        // This filter smooths axis positions in the tracking loop by blending
        // kinematic prediction (pos += rate * dt) with measured position updates.
        position_kf_ = std::make_unique<PositionKalmanFilter>();
        position_kf_->init(axis1_position_, axis2_position_,
                           config_.mount_config.process_noise, config_.mount_config.measurement_noise);
        
        // Initialize HAL interface — create it from config type if not injected
        if (!hal_interface_) {
            // Pass the FULL config (not just the type) so the factory does not
            // initialize the HAL with getDefaultConfig() defaults (e.g.
            // encoder_counts_per_degree = 10000).  CanOpenHAL::initialize() is
            // idempotent and returns early on a second call, so the subsequent
            // initialize(hal_config_) below would otherwise be ignored.
            hal_interface_ = hal::HALFactory::create(hal_config_);
            if (!hal_interface_) {
                MOUNT_LOG_ERROR("Failed to create HAL interface for type={}",
                               static_cast<int>(hal_config_.type));
                return false;
            }
            MOUNT_LOG_INFO("HAL interface created from config");
        }

        // Initialize HAL interface
        if (hal_interface_) {
            // hal_config_ was loaded from config.hal_config and keeps its type
            // (SIMULATED, SERIAL, ETHERNET or GAMEPAD — the supported HAL types).
            hal_config_.name = "MountController_HAL";
            
            if (!hal_interface_->initialize(hal_config_)) {
                MOUNT_LOG_ERROR("Failed to initialize HAL interface");
                return false;
            }
            
            // Create HAL component instances for runtime use during slew, track, and park.
            // These provide MotorControl (position/velocity control), EncoderReader
            // (position feedback), SafetyMonitor (hardware limit checking), and
            // SensorInterface (environmental monitoring) — replacing or augmenting
            // direct CANopen interface calls during operations.
            hal_axis1_motor_ = hal_interface_->createMotorControl(0);
            hal_axis2_motor_ = hal_interface_->createMotorControl(1);
            hal_axis1_encoder_ = hal_interface_->createEncoderReader(0);
            hal_axis2_encoder_ = hal_interface_->createEncoderReader(1);
            hal_safety_monitor_ = hal_interface_->createSafetyMonitor();
            hal_sensor_interface_ = hal_interface_->createSensorInterface();
            
            MOUNT_LOG_DEBUG("HAL components created for axes 0 and 1");
            
            // HAL motors are enabled below (after HAL component creation)
            // so the full CiA 402 enable sequence runs exactly once through
            // the HAL abstraction.
        }

        // ── Slew profile safety clamp ─────────────────────────────────────
        // The commanded slew profile (mount.max_slew_rate / slew_acceleration /
        // tracking_acceleration) must stay below the drive's own limits
        // (motor_config.max_velocity / max_acceleration).  When the two are
        // configured at the same value the drive can trip its internal fault
        // (following error / stall) during an aggressive "Slew & Track"
        // transition, and the HAL safety monitor then reports ERROR.  Clamp the
        // effective profile to 80% of the tightest motor limit so there is
        // always headroom — this is a backstop; the config should also carry a
        // sensible margin.
        {
            double motor_max_vel = std::numeric_limits<double>::max();
            double motor_max_acc = std::numeric_limits<double>::max();
            if (hal_axis1_motor_) {
                motor_max_vel = std::min(motor_max_vel, hal_axis1_motor_->getConfiguration().max_velocity);
                motor_max_acc = std::min(motor_max_acc, hal_axis1_motor_->getConfiguration().max_acceleration);
            }
            if (hal_axis2_motor_) {
                motor_max_vel = std::min(motor_max_vel, hal_axis2_motor_->getConfiguration().max_velocity);
                motor_max_acc = std::min(motor_max_acc, hal_axis2_motor_->getConfiguration().max_acceleration);
            }
            constexpr double kSlewSafetyFactor = 0.8;
            if (std::isfinite(motor_max_vel) && motor_max_vel > 0.0) {
                const double capped_vel = motor_max_vel * kSlewSafetyFactor;
                if (config_.mount_config.max_slew_rate > capped_vel) {
                    MOUNT_LOG_WARN("Clamping max_slew_rate {:.1f}°/s to {:.1f}°/s "
                                   "(80% of motor limit {:.1f}°/s)",
                                   config_.mount_config.max_slew_rate, capped_vel, motor_max_vel);
                    config_.mount_config.max_slew_rate = capped_vel;
                }
            }
            if (std::isfinite(motor_max_acc) && motor_max_acc > 0.0) {
                const double capped_acc = motor_max_acc * kSlewSafetyFactor;
                if (config_.mount_config.slew_acceleration > capped_acc) {
                    MOUNT_LOG_WARN("Clamping slew_acceleration {:.1f}°/s² to {:.1f}°/s² "
                                   "(80% of motor limit {:.1f}°/s²)",
                                   config_.mount_config.slew_acceleration, capped_acc, motor_max_acc);
                    config_.mount_config.slew_acceleration = capped_acc;
                }
                if (config_.mount_config.tracking_acceleration > capped_acc) {
                    config_.mount_config.tracking_acceleration = capped_acc;
                }
            }
        }

        // Enable HAL motors and sync positions.  All drive control is routed
        // through the HAL abstractions (MotorControl/EncoderReader/SafetyMonitor).
        if (hal_axis1_motor_ && hal_axis2_motor_) {
            
            // Enable motors for axes 0 (HA/RA) and 1 (Dec).
            // In real hardware, motors are enabled during power-up; for the
            // simulated HAL this is a no-op success.  Log progress so the
            // operator knows the controller is not hung, just waiting for drives.
            MOUNT_LOG_INFO("Enabling HAL axis 0...");
            if (!hal_axis1_motor_->enable()) {
                MOUNT_LOG_WARN("Failed to enable axis 0 motor");
            }
            
            MOUNT_LOG_INFO("Enabling HAL axis 1...");
            if (!hal_axis2_motor_->enable()) {
                MOUNT_LOG_WARN("Failed to enable axis 1 motor");
            }

            // ── Sync internal state with actual drive positions ──────
            // After enabling the motors, read their actual positions BEFORE
            // sending any position targets.  This prevents uncontrolled
            // rotations at max_slew_rate when the drive remembers its
            // position from before a restart (e.g. after config change).
            //
            // For incremental encoders the park position is used as a
            // fallback when the drive does not respond to position queries.
            bool drive_positions_read = false;
            bool pos0_valid = false;
            bool pos1_valid = false;
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                try {
                    double pos0 = 0.0, pos1 = 0.0;
                    bool have_pos = false;
                    // For absolute encoders the encoder reader performs a direct
                    // SDO position read.  The motor's getActualPosition() only
                    // returns the cached value, which is still zero before the
                    // HAL monitor loop starts — using it here would leave the
                    // internal state at (0,0)/park while the drive is physically
                    // elsewhere, and the first move would command a multi-turn
                    // slew.  Reading the true position prevents that.
                    if (config_.mount_config.encoders_absolute &&
                        hal_axis1_encoder_ && hal_axis2_encoder_) {
                        const auto enc1 = hal_axis1_encoder_->read();
                        const auto enc2 = hal_axis2_encoder_->read();
                        if (std::isfinite(enc1.position_deg) &&
                            std::isfinite(enc2.position_deg)) {
                            pos0 = applyAxis1Inversion(enc1.position_deg);
                            pos1 = applyAxis2Inversion(enc2.position_deg);
                            have_pos = true;
                        }
                    }
                    if (!have_pos) {
                        pos0 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                        pos1 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                        have_pos = std::isfinite(pos0) && std::isfinite(pos1);
                    }
                    if (have_pos) {
                        // Adopt the drive counter into the telescope frame ONLY
                        // when it is a trusted source (authoritative HAL, a real
                        // absolute-encoder reader, or an established Home).  For
                        // an un-homed drive the multi-turn counter is arbitrary
                        // (it resets on power cycle), so adopting it would show
                        // a bogus sky position until the next Home.  Keep the
                        // park-position initialisation and let homed=false flag
                        // "not homed" in the UI instead.
                        if (drivePositionIsTrusted()) {
                            pos0_valid = (std::abs(pos0) > 0.001);
                            pos1_valid = (std::abs(pos1) > 0.001);
                            if (pos0_valid) {
                                axis1_position_ = pos0;
                                raw_servo_axis1_position_ = pos0;
                            }
                            if (pos1_valid) {
                                axis2_position_ = pos1;
                                raw_servo_axis2_position_ = pos1;
                            }
                            drive_positions_read = (pos0_valid || pos1_valid);
                            MOUNT_LOG_INFO("Synced internal state to drive positions: "
                                          "axis1={:.4f}° (from_drive={}), axis2={:.4f}° (from_drive={})",
                                          axis1_position_, pos0_valid,
                                          axis2_position_, pos1_valid);
                        } else {
                            MOUNT_LOG_WARN("Drive position not trusted (not homed, no "
                                          "absolute encoder reader) — keeping park "
                                          "position; Home required. Drive raw: "
                                          "axis1={:.2f}° axis2={:.2f}°",
                                          pos0, pos1);
                        }
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("Could not read drive positions during init: {}", e.what());
                }
            }

            // Set position targets only for axes where we read an actual
            // drive position.  For incremental encoders that returned 0.0
            // we kept the park-position value — sending that as a target
            // would cause an unwanted slew (e.g. 0° → 32400°).
            if (pos0_valid) {
                hal_axis1_motor_->setPosition(axis1_position_,
                                              config_.mount_config.max_slew_rate,
                                              config_.mount_config.slew_acceleration);
            }
            if (pos1_valid) {
                hal_axis2_motor_->setPosition(axis2_position_,
                                              config_.mount_config.max_slew_rate,
                                              config_.mount_config.slew_acceleration);
            }
            MOUNT_LOG_DEBUG("Position targets set: axis1={} axis2={} (drive_positions_read={})",
                           pos0_valid, pos1_valid, drive_positions_read);

            // Stop both axes to cancel any residual motion from motor
            // power-on (motorRun).  Some BLDC drives twitch or drift
            // briefly when enabled; an explicit stop ensures they are
            // stationary before normal operation begins.
            hal_axis1_motor_->stop();
            hal_axis2_motor_->stop();

            // Start HAL monitor thread — reads status, temperature,
            // encoder position, and multi-turn angle from the drive
            // at regular intervals via the CAN bus.
            if (hal_interface_) {
                hal_interface_->start();
                MOUNT_LOG_INFO("HAL monitor started for periodic CAN status reads");
            }
        }
        
        // Configure TPointModel with mount and telescope physical parameters.
        // R5: setMountParameters() now implemented — mount_height scales the
        // refraction correction (barometric altitude factor) and pier_west/east
        // select the active pier, flipping the AN (axis non-perpendicularity)
        // Dec term sign.
        tpoint_model_->setMountParameters(config_.mount_config.mount_height,
                                          config_.mount_config.pier_west,
                                          config_.mount_config.pier_east);
        tpoint_model_->setTelescopeParameters(config.focal_length,
                                              config.aperture,
                                              config.tube_length);
        
        // Enable TPoint error terms from configuration.
        // Respects user's explicit term selection; falls back to DEFAULT_TERMS
        // if the config value is 0 (uninitialized).
        {
            uint32_t enabled_terms = config.calibration_config.tpoint_enabled_terms;
            if (enabled_terms == 0) {
                enabled_terms = models::TPointTerms::DEFAULT_TERMS;
            }
            tpoint_model_->setEnabledTerms(enabled_terms);
            // Store the effective bitmask for later use in runTPointCalibration
            tpoint_enabled_terms_ = enabled_terms;
        }
        
        // Set observer location on AstronomicalCalculations so coordinate
        // conversions (equatorialToHorizontal, horizontalToEquatorial) and
        // refraction calculations use the configured latitude/longitude.
        if (astro_calc_) {
            astro_calc_->setObserverLocation(config_.mount_config.latitude, config_.mount_config.longitude, config_.mount_config.altitude);
        }
        
        // Open the gamepad device for live state reporting (UI) only.
        // The axis-control loop (gamepadLoop) is NEVER auto-started —
        // it would flood CANopen with velocity commands and fight
        // normal slewing/tracking.  UI shows live axes/buttons but
        // the mount is never driven by the gamepad.
        initGamepadInput();

        // Start the tracking/guiding CSV logger (no-op while disabled).
        startTrackingCsvLogger();

        // Start the in-memory velocity history sampler (status-derived).
        configureVelocityHistory();
        startVelocityHistorySampler();

        return true;
    }
    
    void shutdown() {
        tracking_csv_logger_.stop();
        stopVelocityHistorySampler();
        // Idempotency guard: if already UNINITIALIZED, return immediately.
        // Prevents double-shutdown issues such as hal_interface_->shutdown()
        // being called twice, or redundant joinWorkThread()/HAL teardown.
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            if (state_ == MountStatus::State::UNINITIALIZED) {
                return;
            }
        }
        stop();
        // The supervisor may still be inside startTracking() after stop() only
        // if it was already in flight; join it before tearing down HAL/mutexes
        // so it cannot dereference a destroyed Impl.
        stopSupervisor();
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            state_ = MountStatus::State::UNINITIALIZED;
        }
        // Notify AFTER releasing state_mutex_ (lock scope ended above)
        notifyStatusChanged();  // any → UNINITIALIZED
        // Wait for any background thread to finish before destroying members
        joinWorkThread();
        
        // Shut down HAL components in reverse creation order.
        hal_sensor_interface_.reset();
        hal_safety_monitor_.reset();
        hal_axis1_encoder_.reset();
        hal_axis2_encoder_.reset();
        if (hal_axis1_motor_) hal_axis1_motor_->disable();
        if (hal_axis2_motor_) hal_axis2_motor_->disable();
        hal_axis1_motor_.reset();
        hal_axis2_motor_.reset();
        if (hal_interface_) {
            hal_interface_->stop();
            hal_interface_->shutdown();
        }
        stopGamepad();
    }
    
    bool slewToEquatorial(double ra, double dec) {
        // A new operator command supersedes any pending auto-restart.  Wait for
        // an in-flight supervisor action so the restart cannot win the race.
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        // Reject non-finite coordinates to prevent infinite loops in HA normalization
        if (!std::isfinite(ra) || !std::isfinite(dec)) {
            return false;
        }

        // Reject out-of-range Dec early.  A Dec outside [-90°, 90°] is invalid
        // astronomical input and would otherwise produce a servo target that
        // exceeds the Dec soft limits (the "target exceeds soft limits:
        // axis2=134°" symptom seen right after start when a client replays a
        // stale target).  Log the request so the caller is identifiable.
        if (dec < -90.0 || dec > 90.0) {
            MOUNT_LOG_ERROR("slewToEquatorial: rejecting invalid Dec={:.4f}° "
                            "(expected [-90, 90]); RA={:.6f}h",
                            dec, ra);
            return false;
        }
        MOUNT_LOG_INFO("slewToEquatorial: RA={:.6f}h Dec={:.4f}°", ra, dec);

        if (motionRequiresHome()) {
            MOUNT_LOG_ERROR("slewToEquatorial rejected: mount not homed. Perform Home "
                            "before slewing — the CANopen drive counter has not been "
                            "zeroed, so an absolute slew would send the axis far from "
                            "the physical position.");
            return false;
        }
        
        // Lock thread_mutex_ across the entire join + state-check + create sequence
        // to prevent data races on work_thread_ from concurrent calls.
        // The work thread never touches thread_mutex_, so no deadlock risk.
        {
            std::lock_guard<std::shared_mutex> tlock(*thread_mutex_);
            
            // Signal any running work thread (e.g. tracking loop) to stop before joining.
            // If a tracking loop is running (tracking_active_ = true), joinWorkThreadLocked()
            // would block forever because the tracking loop only exits when tracking_active_
            // becomes false. Setting it here ensures the work thread terminates promptly.
            tracking_active_ = false;
            
            // Join any previous work thread (thread_mutex_ held, state_mutex_ NOT held)
            joinWorkThreadLocked();

            // Explicitly stop the drives before the new slew.  The io writer is
            // already joined (no more commands), but the drive may still be
            // finishing its previous profile — stop it cleanly so the new slew
            // starts from rest instead of racing the old profile.
            if (hal_axis1_motor_) hal_axis1_motor_->stop();
            if (hal_axis2_motor_) hal_axis2_motor_->stop();

            // Re-arm the drives after the shutdown with a VERIFIED CiA 402
            // enable sequence (switch on -> enable operation, then a status-word
            // check for "Operation enabled") instead of a blind sleep.  Without
            // it, setPosition()'s PDO fast path sends the enable-op + "new
            // setpoint" frames back-to-back while the drive is still leaving the
            // shutdown state, latching "set-point acknowledge" (6041h bit12) and
            // faulting (0x1228 seen during calibration).
            if (hal_axis1_motor_) hal_axis1_motor_->reenable();
            if (hal_axis2_motor_) hal_axis2_motor_->reenable();

            // Sync axis1/2_position_ from the physical drive now that any
            // previous move has stopped, so the shortest-path HA/Dec below is
            // computed from the true physical position (not the stale internal
            // one left by the tracking loop).
            refreshPositionsFromHAL();
            
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                
                if (state_ == MountStatus::State::UNINITIALIZED || state_ == MountStatus::State::ERROR) {
                    return false;
                }
                if (state_ == MountStatus::State::SLEWING) {
                    // Stale slew state: the previous work thread has already
                    // been joined above, so no slew monitor is actually running.
                    // Recover by transitioning to IDLE instead of rejecting the
                    // Goto — this keeps repeated INDI Goto operations working
                    // even when a previous slew was interrupted.
                    state_ = MountStatus::State::IDLE;
                }
                if (state_ == MountStatus::State::TRACKING) {
                    // A tracking loop was running; it was signaled to stop
                    // (tracking_active_ = false) and joined above. Transition to
                    // IDLE so the new slew can proceed — allows re-slewing to a
                    // new object while the mount is tracking.
                    state_ = MountStatus::State::IDLE;
                }
                
                // Anchor delta of the HA target relative to the current drive
                // position (telescope degrees).  The periodic soft-limit retarget
                // below uses this instead of re-reading axis1_position_ so a
                // stale position snapshot cannot suppress the whole-turn shift.
                double axis1_anchor_delta_tel = 0.0;
                bool axis1_anchor_delta_valid = false;

                // Convert RA/Dec to mount coordinates
                // For equatorial mounts, axis1 tracks Hour Angle (HA = LST - RA)
                // For CASUAL mounts, RA/Dec is converted to mount-frame alt/az via orientation quaternion
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
                    double ha_hours = lst - ra;
                    // Normalize HA to [-12, 12] hours
                    // Note: finite inputs guarantee finite ha_hours, so no inf-loop risk
                    while (ha_hours > 12.0) ha_hours -= 24.0;
                    while (ha_hours < -12.0) ha_hours += 24.0;
                    
                    // Convert celestial HA/Dec to servo/motor degrees by multiplying
                    // by gear_ratio. The CANopen drive expects position targets in
                    // servo degrees (not telescope degrees), so the celestial target
                    // must be scaled up by the gear reduction ratio.
                    // With gear_ratio=360, 1° telescope = 360° servo.
                    const double ha_gear = config_.mount_config.ha_axis_params.gear_ratio;
                    const double dec_gear = config_.mount_config.dec_axis_params.gear_ratio;
                    
                    // Choose the HA equivalent (mod 24h) closest to the current RA
                    // axis position. Without this, slewing to a target that lies just
                    // across the meridian (a few arcminutes away) would command the
                    // HA axis through almost a full 360° rotation instead of the
                    // short path.
                    const double ha_gear_safe = ha_gear > 0.0 ? ha_gear : 360.0;
                    // axis1_position_ is already in the home-offset-adjusted
                    // (telescope) reference: refreshPositionsFromHAL() stores
                    // pos_drive + home_offset_axis1_ there. Do NOT add the home
                    // offset again.
                    const double current_ha_hours =
                        axis1_position_ / (ha_gear_safe * 15.0);
                    // P0-2: cable-wrap-aware equivalent selection.  The shortest
                    // path is anchored to the current multi-turn coordinate and can
                    // land near the winding stop although the same sky direction is
                    // reachable a whole turn back with far more headroom.
                    auto preferLowWindingHa = [&](double h, double& delta_tel_out) -> double {
                        if (!config_.safety_config.soft_limits_enabled) return h;
                        const double max_w =
                            (config_.safety_config.max_winding_axis1_degrees > 0.0)
                                ? config_.safety_config.max_winding_axis1_degrees : 180.0;
                        const double cur_tel = current_ha_hours * 15.0;
                        const double chosen = preferLowWindingEquivalent(
                            h * 15.0, cur_tel, 360.0,
                            config_.safety_config.soft_limit_axis1_min,
                            config_.safety_config.soft_limit_axis1_max, max_w);
                        delta_tel_out = chosen - cur_tel;
                        return chosen / 15.0;
                    };
                    double ha_delta = ha_hours - current_ha_hours;
                    while (ha_delta > 12.0) ha_delta -= 24.0;
                    while (ha_delta < -12.0) ha_delta += 24.0;
                    ha_hours = current_ha_hours + ha_delta;
                    axis1_anchor_delta_tel = ha_delta * 15.0;
                    axis1_anchor_delta_valid = true;
                    if (config_.safety_config.soft_limits_enabled) {
                        double delta_tel = 0.0;
                        const double preferred = preferLowWindingHa(ha_hours, delta_tel);
                        if (std::abs(preferred - ha_hours) > 1e-6) {
                            MOUNT_LOG_INFO("slewToEquatorial: HA {:.2f}° leaves too little cable "
                                           "headroom — using low-winding equivalent {:.2f}°",
                                           ha_hours * 15.0, preferred * 15.0);
                            ha_hours = preferred;
                            axis1_anchor_delta_tel = delta_tel;
                        }
                    }
                    
                    // Use TPOINT model to correct the mount position for systematic errors.
                    // computeTPointMountTarget() inverts the fitted model with a
                    // fixed-point iteration anchored to the target's LST frame; it
                    // handles constant index-error terms correctly (unlike the old
                    // predictMountPosition() call, which degenerated to HA≈0).
                    if (tpoint_calibrated_) {
                        double mount_ha = 0.0, mount_dec = 0.0;
                        if (!computeTPointMountTarget(ra, dec, lst, mount_ha, mount_dec)) {
                            MOUNT_LOG_WARN("slewToEquatorial: TPOINT target inversion failed; "
                                           "falling back to uncorrected target");
                            mount_ha = lst - ra;
                            mount_dec = dec;
                        }
                        // Same shortest-path selection for the TPOINT-corrected HA.
                        double tpoint_delta = mount_ha - current_ha_hours;
                        while (tpoint_delta > 12.0) tpoint_delta -= 24.0;
                        while (tpoint_delta < -12.0) tpoint_delta += 24.0;
                        mount_ha = current_ha_hours + tpoint_delta;
                        axis1_anchor_delta_tel = tpoint_delta * 15.0;
                        axis1_anchor_delta_valid = true;
                        if (config_.safety_config.soft_limits_enabled) {
                            double delta_tel = 0.0;
                            const double preferred = preferLowWindingHa(mount_ha, delta_tel);
                            if (std::abs(preferred - mount_ha) > 1e-6) {
                                MOUNT_LOG_INFO("slewToEquatorial: TPOINT HA {:.2f}° leaves too little "
                                               "cable headroom — using low-winding equivalent {:.2f}°",
                                               mount_ha * 15.0, preferred * 15.0);
                                mount_ha = preferred;
                                axis1_anchor_delta_tel = delta_tel;
                            }
                        }
                        axis1_target_ = mount_ha * 15.0 * ha_gear - home_offset_axis1_;  // Convert hours→degrees→servo degrees, adjust for Home offset
                        // TPOINT returns a folded astronomical Dec; resolve it to the
                        // pier-side equivalent nearest the current physical Dec axis
                        // (same as the uncorrected path below), otherwise the target can
                        // land ~180° (opposite pier) from the drive.
                        const double dec_gear_safe_tp = dec_gear > 0.0 ? dec_gear : 360.0;
                        mount_dec = resolveDecTarget(mount_dec, axis2_position_ / dec_gear_safe_tp);
                        axis2_target_ = mount_dec * dec_gear - home_offset_axis2_;
                    } else {
                        axis1_target_ = ha_hours * 15.0 * ha_gear - home_offset_axis1_;  // Convert hours→degrees→servo degrees, adjust for Home offset
                        // Resolve the Dec target to the pier-side equivalent nearest
                        // to the current physical Dec axis position (see
                        // resolveDecTarget()), so "slew to current position" does
                        // not drive the Dec axis 60–180° (or a full 360°) away.
                        const double dec_gear_safe_se = dec_gear > 0.0 ? dec_gear : 360.0;
                        const double cur_dec_tel_se = axis2_position_ / dec_gear_safe_se;
                        const double resolved_dec_se = resolveDecTarget(dec, cur_dec_tel_se);
                        axis2_target_ = resolved_dec_se * dec_gear_safe_se - home_offset_axis2_;
                        MOUNT_LOG_INFO("slewToEquatorial Dec: requested={:.4f}° current={:.4f}° resolved={:.4f}°",
                                       dec, cur_dec_tel_se, resolved_dec_se);
                    }
                } else if (config_.mount_config.mount_type == config::MountType::CASUAL) {
                    // Convert RA/Dec to mount-frame alt/az using the orientation quaternion.
                    // Multiply by gear_ratio to convert telescope degrees → servo degrees.
                    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                    auto [mount_alt, mount_az] = astro_calc_->equatorialToMountOrientation(
                        ra, dec, jd, mount_orientation_.quaternion,
                        config_.mount_config.axis_convention);
                    const double ha_gear_se = config_.mount_config.ha_axis_params.gear_ratio;
                    const double dec_gear_se = config_.mount_config.dec_axis_params.gear_ratio;
                    if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                        // axis1 = hour-angle-like (θ2): periodic → shortest-path wrap so the
                        // drive does not unwind turns crossing the 0°/360° boundary.
                        double full_turn_a1_se = 360.0 * ha_gear_se;
                        double raw_a1_se = mount_alt * ha_gear_se - home_offset_axis1_;
                        axis1_target_ = wrapShortestPath(raw_a1_se, axis1_position_ - home_offset_axis1_, full_turn_a1_se);
                        // axis2 = declination-like (θ1): resolve to nearest pier-side equivalent.
                        const double dec_gear_safe_se = dec_gear_se > 0.0 ? dec_gear_se : 360.0;
                        axis2_target_ = resolveDecTarget(mount_az, axis2_position_ / dec_gear_safe_se) * dec_gear_safe_se - home_offset_axis2_;
                    } else {
                        // ALT_AZ_LIKE: axis1 = altitude-like (no wrapping), axis2 = azimuth-like (shortest path).
                        axis1_target_ = mount_alt * ha_gear_se - home_offset_axis1_;
                        double full_turn_se = 360.0 * dec_gear_se;
                        double raw_az_target_se = mount_az * dec_gear_se - home_offset_axis2_;
                        axis2_target_ = wrapShortestPath(raw_az_target_se, axis2_position_ - home_offset_axis2_, full_turn_se);
                    }
                } else {  // ALT_AZ
                    // Convert RA/Dec to true horizontal coordinates (altitude, azimuth).
                    // Refraction is NOT applied here — it's compensated during tracking.
                    // Canonical ALT_AZ convention (analiza_typow_montazu.md §6.1):
                    //   axis1 = altitude, axis2 = azimuth.
                    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                    auto [true_alt, true_az] = astro_calc_->equatorialToHorizontal(ra, dec, jd, false);
                    const double ha_gear_az = config_.mount_config.ha_axis_params.gear_ratio;
                    const double dec_gear_az = config_.mount_config.dec_axis_params.gear_ratio;

                    // Altitude → axis1 servo (no wrapping; physical range [0°, 90°]).
                    axis1_target_ = true_alt * ha_gear_az - home_offset_axis1_;

                    // Azimuth axis (axis2 for ALT_AZ): find target nearest to current
                    // position to avoid the drive unwinding many revolutions.
                    double full_turn_az = 360.0 * dec_gear_az;
                    double raw_az_target_eq = true_az * dec_gear_az - home_offset_axis2_;
                    axis2_target_ = wrapShortestPath(raw_az_target_eq, axis2_position_ - home_offset_axis2_, full_turn_az);
                }
                
                // Check soft limits before initiating slew.
                // Canonical convention: axis1 = altitude(-like) → limited; axis2 =
                // azimuth(-like) → wraps, so its configured limits do not apply
                // (see docs/pl/analiza_typow_montazu.md §6.1).
                // Convert servo-degree targets to telescope degrees for limit comparison.
                if (config_.safety_config.soft_limits_enabled) {
                    const double ha_gear_lim = haGear();
                    const double dec_gear_lim = decGear();
                    // axisN_target_ is stored in RAW servo degrees (home offset already
                    // subtracted: target = telescope*gear - home_offset).  Add the home
                    // offset back before dividing by gear_ratio so the soft-limit check
                    // compares against the actual telescope coordinate.
                    double telescope_axis1 = (axis1_target_ + home_offset_axis1_) / ha_gear_lim;
                    double telescope_axis2 = (axis2_target_ + home_offset_axis2_) / dec_gear_lim;
                    // Fold the raw multi-turn Dec to [-90°, 90°] for the
                    // soft-limit comparison (the raw target keeps the multi-turn
                    // window; only the check is folded).
                    telescope_axis2 = foldDecLike(telescope_axis2);

                    // HA-like axis1 (EQUATORIAL, and CASUAL in EQUATORIAL_LIKE
                    // convention) is periodic.  The shortest-path anchor above
                    // can land beyond the absolute cable-wrap limit while the
                    // same sky direction is reachable a whole turn back, inside
                    // the allowed range.  Retarget to that in-limit equivalent:
                    // both endpoints lie inside the configured winding range, so
                    // the drive interpolates between two in-range coordinates and
                    // cannot over-wind the cable.  The move may be a long unwind
                    // (up to <360°) when the accumulated coordinate sits near a
                    // limit; refusing it used to abort auto-bootstrap/TPOINT
                    // calibration with "target exceeds soft limits".
                    if (config_.mount_config.mount_type == config::MountType::EQUATORIAL ||
                        (config_.mount_config.mount_type == config::MountType::CASUAL &&
                         config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE)) {
                        // Prefer the anchored shortest-path delta (computed
                        // directly from the HA selection); fall back to the
                        // drive position only for branches that did not record
                        // an explicit anchor delta.
                        const double anchor_delta_tel = axis1_anchor_delta_valid
                            ? axis1_anchor_delta_tel
                            : (telescope_axis1 - axis1_position_ / ha_gear_lim);
                        const double retargeted = retargetPeriodicAxisWithinLimits(
                            telescope_axis1, anchor_delta_tel, 360.0,
                            config_.safety_config.soft_limit_axis1_min,
                            config_.safety_config.soft_limit_axis1_max);
                        if (retargeted != telescope_axis1) {
                            MOUNT_LOG_INFO("slewToEquatorial: HA target {:.2f}° is outside "
                                           "the soft limits; using in-limit equivalent {:.2f}° "
                                           "(anchored delta {:.2f}°)",
                                           telescope_axis1, retargeted, anchor_delta_tel);
                            telescope_axis1 = retargeted;
                            axis1_target_ = retargeted * ha_gear_lim - home_offset_axis1_;
                        }
                    }

                    const bool limit_violation =
                        targetExceedsSoftLimits(telescope_axis1, telescope_axis2);
                    if (limit_violation) {
                        MOUNT_LOG_WARN("SlewToEquatorial target exceeds soft limits: "
                                 "telescope axis1={:.1f}°, axis2={:.1f}° | limits=({:.1f},{:.1f})/({:.1f},{:.1f})",
                                 telescope_axis1, telescope_axis2,
                                 config_.safety_config.soft_limit_axis1_min, config_.safety_config.soft_limit_axis1_max,
                                 config_.safety_config.soft_limit_axis2_min, config_.safety_config.soft_limit_axis2_max);
                        state_ = MountStatus::State::IDLE;
                        return false;  // callback skipped: no state change from caller's perspective
                    }
                }

                // P2.7: full slew diagnostic — requested vs resolved target.
                MOUNT_LOG_INFO("slewToEquatorial resolved: axis1_target={:.2f}° axis2_target={:.2f}° "
                               "(servo) | current=({:.2f}°, {:.2f}°)",
                               axis1_target_, axis2_target_, axis1_position_, axis2_position_);

                // Apply per-axis rotation direction inversion after soft limit check
                // A slew interrupts any in-flight meridian flip and re-points the
                // telescope to the natural pier side.  Clear the flip flags so the
                // UI/status stops reporting "flip in progress" and the soft-limit /
                // flip-trigger gating re-enables (a slew previously left
                // meridian_flip_in_progress_ latched true).
                meridian_flip_in_progress_ = false;
                meridian_flip_pending_ = false;
                meridian_flipped_ = false;
                state_ = MountStatus::State::SLEWING;
                slew_count_++;
            }  // state_mutex_ released
            
            // Notify status callback outside state_mutex_ lock
            notifyStatusChanged();  // IDLE → SLEWING
            
            // Use HAL motor control or CANopen interface if available
            // (outside state_mutex_, but inside thread_mutex_)
            bool motion_start_failure = false;
            const double SLEW_VELOCITY = config_.mount_config.max_slew_rate;
            const double SLEW_ACCELERATION = config_.mount_config.slew_acceleration;
            
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                // HAL path: use MotorControl::setPosition() for position mode slewing
                bool axis1_ok = hal_axis1_motor_->setPosition(axis1_target_, SLEW_VELOCITY, SLEW_ACCELERATION);
                bool axis2_ok = hal_axis2_motor_->setPosition(axis2_target_, SLEW_VELOCITY, SLEW_ACCELERATION);
                
                if (!axis1_ok || !axis2_ok) {
                    motion_start_failure = true;
                    {
                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                        state_ = MountStatus::State::IDLE;
                    }
                    // SLEWING → IDLE due to HAL motor failure, notify outside lock
                    notifyStatusChanged();
                }
            }
            
            if (motion_start_failure) {
                return false;
            }
            
            // Background monitoring thread – waits for axes to reach target.
            // Compute a slew watchdog timeout from the distance to be travelled and
            // the configured slew velocity, with a generous safety margin and a
            // minimum floor.  Real-hardware slews (HAL/CANopen) previously polled
            // forever if the mount never reached the target (mechanical stall,
            // drive fault, lost comms) — hanging the monitoring thread and blocking
            // subsequent operations.  The simulated path keeps its own fixed timeout.
            double slew_timeout_s = 120.0;
            if (SLEW_VELOCITY > 0.0) {
                double dist1 = std::abs(axis1_target_ - axis1_position_);
                double dist2 = std::abs(axis2_target_ - axis2_position_);
                double max_dist = std::max(dist1, dist2);
                double est_s = max_dist / SLEW_VELOCITY;
                slew_timeout_s = std::max(60.0, est_s * 3.0 + 60.0);
            }
            
            work_thread_ = std::thread([this, slew_timeout_s]() {
                runSlewMonitor(slew_timeout_s);
            });
        }  // end thread_mutex_ scope
        
        return true;
    }

    /// P2-10: rotate the HA axis back toward zero winding by one full turn.
    ///
    /// Requires an IDLE equatorial mount.  The HA axis is rotated 360° in the
    /// direction that reduces |winding| while the Dec axis holds its position.
    /// The commanded target is checked against the HA soft limits first, so the
    /// move can only ever land inside the allowed cable range.
    bool unwindHa() {
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        if (config_.mount_config.mount_type != config::MountType::EQUATORIAL) {
            MOUNT_LOG_WARN("unwindHa rejected: only EQUATORIAL mounts have an HA winding");
            return false;
        }
        if (motionRequiresHome()) {
            MOUNT_LOG_ERROR("unwindHa rejected: mount not homed — perform Home first");
            return false;
        }
        {
            std::lock_guard<std::shared_mutex> tlock(*thread_mutex_);
            tracking_active_ = false;
            joinWorkThreadLocked();
            if (hal_axis1_motor_) hal_axis1_motor_->stop();
            if (hal_axis2_motor_) hal_axis2_motor_->stop();
            if (hal_axis1_motor_) hal_axis1_motor_->reenable();
            if (hal_axis2_motor_) hal_axis2_motor_->reenable();
            refreshPositionsFromHAL();

            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                if (state_ != MountStatus::State::IDLE) {
                    MOUNT_LOG_WARN("unwindHa rejected: mount is not IDLE (state={})",
                                   static_cast<int>(state_));
                    return false;
                }
                const double ha_gear = haGear();
                if (!(ha_gear > 0.0) || !std::isfinite(axis1_position_)) {
                    return false;
                }
                const double winding_tel = axis1_position_ / ha_gear;
                if (std::abs(winding_tel) < 1.0) {
                    MOUNT_LOG_INFO("unwindHa: HA winding {:.2f}° is already near zero — nothing to do",
                                   winding_tel);
                    return false;
                }
                const double unwound_tel = winding_tel - std::copysign(360.0, winding_tel);
                if (unwound_tel < config_.safety_config.soft_limit_axis1_min - 1e-9 ||
                    unwound_tel > config_.safety_config.soft_limit_axis1_max + 1e-9) {
                    MOUNT_LOG_WARN("unwindHa rejected: target HA {:.2f}° is outside the HA soft "
                                   "limits [{:.1f}, {:.1f}]",
                                   unwound_tel,
                                   config_.safety_config.soft_limit_axis1_min,
                                   config_.safety_config.soft_limit_axis1_max);
                    return false;
                }
                axis1_target_ = unwound_tel * ha_gear - home_offset_axis1_;
                axis2_target_ = axis2_position_ - home_offset_axis2_;  // hold Dec
                meridian_flip_in_progress_ = false;
                meridian_flip_pending_ = false;
                meridian_flipped_ = false;
                state_ = MountStatus::State::SLEWING;
                slew_count_++;
                MOUNT_LOG_INFO("unwindHa: rotating HA {:.1f}° → {:.1f}° (one full turn toward zero winding)",
                               winding_tel, unwound_tel);
            }
            notifyStatusChanged();  // IDLE → SLEWING

            const double SLEW_VELOCITY = config_.mount_config.max_slew_rate;
            const double SLEW_ACCELERATION = config_.mount_config.slew_acceleration;
            bool motion_start_failure = false;
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                bool axis1_ok = false, axis2_ok = false;
                try {
                    axis1_ok = hal_axis1_motor_->setPosition(axis1_target_, SLEW_VELOCITY, SLEW_ACCELERATION);
                    axis2_ok = hal_axis2_motor_->setPosition(axis2_target_, SLEW_VELOCITY, SLEW_ACCELERATION);
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("unwindHa: HAL setPosition failed: {}", e.what());
                }
                if (!axis1_ok || !axis2_ok) {
                    motion_start_failure = true;
                    {
                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                        state_ = MountStatus::State::IDLE;
                    }
                    notifyStatusChanged();
                }
            }
            if (motion_start_failure) {
                return false;
            }

            double slew_timeout_s = 120.0;
            if (SLEW_VELOCITY > 0.0) {
                slew_timeout_s = std::max(60.0, (360.0 / SLEW_VELOCITY) * 3.0 + 60.0);
            }
            work_thread_ = std::thread([this, slew_timeout_s]() {
                runSlewMonitor(slew_timeout_s);
            });
        }
        return true;
    }
    
    bool slewToHorizontal(double altitude, double azimuth) {
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        // Reject non-finite coordinates
        if (!std::isfinite(altitude) || !std::isfinite(azimuth)) {
            return false;
        }

        if (motionRequiresHome()) {
            MOUNT_LOG_ERROR("slewToHorizontal rejected: mount not homed. Perform Home "
                            "before slewing — the CANopen drive counter has not been "
                            "zeroed, so an absolute slew would send the axis far from "
                            "the physical position.");
            return false;
        }
        
        // Lock thread_mutex_ across join + state-check + create to prevent data race
        {
            std::lock_guard<std::shared_mutex> tlock(*thread_mutex_);
            
            // Signal any running work thread (e.g. tracking loop) to stop before joining.
            // If a tracking loop is running (tracking_active_ = true), joinWorkThreadLocked()
            // would block forever because the tracking loop only exits when tracking_active_
            // becomes false. Setting it here ensures the work thread terminates promptly.
            tracking_active_ = false;
            
            // Join any previous work thread (thread_mutex_ held, state_mutex_ NOT held)
            joinWorkThreadLocked();

            // Explicitly stop the drives before the new slew (see
            // slewToEquatorial for rationale).
            if (hal_axis1_motor_) hal_axis1_motor_->stop();
            if (hal_axis2_motor_) hal_axis2_motor_->stop();
            
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                
                if (state_ == MountStatus::State::UNINITIALIZED || state_ == MountStatus::State::ERROR) return false;
                if (state_ == MountStatus::State::SLEWING) {
                    // Stale slew state: the previous work thread has already
                    // been joined above, so no slew monitor is actually running.
                    state_ = MountStatus::State::IDLE;
                }
                if (state_ == MountStatus::State::TRACKING) {
                    // Tracking loop was signaled to stop (tracking_active_ = false)
                    // and joined above. Transition to IDLE so the new slew can proceed.
                    state_ = MountStatus::State::IDLE;
                }
                
                if (config_.mount_config.mount_type == config::MountType::CASUAL) {
                    // CASUAL mount: transform true horizontal (alt/az) to mount-frame coordinates
                    // using the mount orientation quaternion Q (ENU → mount frame rotation).
                    //
                    // Coordinate convention (matching astronomical_calculations.cpp):
                    //   ENU frame:     x = north, y = east, z = up
                    //   Mount frame:   x = north, y = east, z = up (mount zenith)
                    //
                    // Pipeline:
                    //   1. Horizontal (alt, az) → Cartesian ENU vector {north, east, up}
                    //   2. Apply quaternion Q to rotate from ENU to mount frame
                    //   3. Mount-frame Cartesian → mount (alt, az) angles
                    
                    // Step 1: Horizontal (alt, az) → Cartesian ENU vector {north, east, up}
                    double alt_rad = altitude * M_PI / 180.0;
                    double az_rad = azimuth * M_PI / 180.0;
                    double ce = std::cos(alt_rad);
                    double horiz_north = ce * std::cos(az_rad);   // North
                    double horiz_east  = ce * std::sin(az_rad);   // East
                    double horiz_up    = std::sin(alt_rad);       // Up
                    
                    // Step 2: Apply quaternion Q: v' = v + 2*qw*(q×v) + 2*(q×(q×v))
                    // where q = (qx, qy, qz) is the vector part, qw the scalar part
                    double qx = mount_orientation_.quaternion[0];
                    double qy = mount_orientation_.quaternion[1];
                    double qz = mount_orientation_.quaternion[2];
                    double qw = mount_orientation_.quaternion[3];
                    
                    // q × v
                    double cross_x = qy * horiz_up  - qz * horiz_east;
                    double cross_y = qz * horiz_north - qx * horiz_up;
                    double cross_z = qx * horiz_east - qy * horiz_north;
                    
                    // q × (q × v)
                    double cross2_x = qy * cross_z - qz * cross_y;
                    double cross2_y = qz * cross_x - qx * cross_z;
                    double cross2_z = qx * cross_y - qy * cross_x;
                    
                    double mount_north = horiz_north + 2.0 * qw * cross_x + 2.0 * cross2_x;
                    double mount_east  = horiz_east  + 2.0 * qw * cross_y + 2.0 * cross2_y;
                    double mount_up    = horiz_up    + 2.0 * qw * cross_z + 2.0 * cross2_z;
                    
                    // Step 3: Mount-frame Cartesian → mount (alt, az) angles
                    double norm = std::sqrt(mount_north * mount_north + mount_east * mount_east + mount_up * mount_up);
                    if (norm > 0.0) {
                        mount_north /= norm;
                        mount_east  /= norm;
                        mount_up    /= norm;
                    }
                    // Mount alt = asin(up), Mount az = atan2(east, north)
                    double mount_alt_rad = std::asin(std::clamp(mount_up, -1.0, 1.0));
                    double mount_az_rad = std::atan2(mount_east, mount_north);
                    double mount_alt = mount_alt_rad * 180.0 / M_PI;
                    double mount_az = mount_az_rad * 180.0 / M_PI;
                    if (mount_az < 0.0) mount_az += 360.0;
                    
                    // Canonical convention (analiza_typow_montazu.md §6.1):
                    //   axis1 = altitude-like (mount frame), axis2 = azimuth-like (mount frame)
                    // (identical to ALT_AZ and to startTracking() for CASUAL).
                    const double ha_gear_sh = config_.mount_config.ha_axis_params.gear_ratio;
                    const double dec_gear_sh = config_.mount_config.dec_axis_params.gear_ratio;
                    if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                        // axis1 = hour-angle-like (θ2 = mount_az): shortest path; axis2 = dec-like (θ1 = mount_alt).
                        double full_turn_a1_sh = 360.0 * ha_gear_sh;
                        double raw_a1_sh = mount_az * ha_gear_sh - home_offset_axis1_;
                        axis1_target_ = wrapShortestPath(raw_a1_sh, axis1_position_ - home_offset_axis1_, full_turn_a1_sh);
                        const double dec_gear_safe_sh = dec_gear_sh > 0.0 ? dec_gear_sh : 360.0;
                        axis2_target_ = resolveDecTarget(mount_alt, axis2_position_ / dec_gear_safe_sh) * dec_gear_safe_sh - home_offset_axis2_;
                    } else {
                        // axis1 = altitude-like (θ1 = mount_alt): no wrapping; axis2 = azimuth-like (θ2 = mount_az): shortest path.
                        axis1_target_ = mount_alt * ha_gear_sh - home_offset_axis1_;
                        double full_turn_sh = 360.0 * dec_gear_sh;
                        double raw_az_target_sh = mount_az * dec_gear_sh - home_offset_axis2_;
                        axis2_target_ = wrapShortestPath(raw_az_target_sh, axis2_position_ - home_offset_axis2_, full_turn_sh);
                    }
                } else {
                    // ALT_AZ mounts: canonical convention axis1 = altitude, axis2 = azimuth.
                    // The CANopen drive expects servo degrees, so multiply by gear_ratio.
                    const double ha_gear_h = config_.mount_config.ha_axis_params.gear_ratio;
                    const double dec_gear_h = config_.mount_config.dec_axis_params.gear_ratio;
                    // Altitude → axis1 servo (no wrapping; physical range [0°, 90°]).
                    axis1_target_ = altitude * ha_gear_h - home_offset_axis1_;
                    // Azimuth axis (axis2): shortest path so the drive does not unwind turns.
                    double full_turn_h = 360.0 * dec_gear_h;
                    double raw_az_target_h = azimuth * dec_gear_h - home_offset_axis2_;
                    axis2_target_ = wrapShortestPath(raw_az_target_h, axis2_position_ - home_offset_axis2_, full_turn_h);
                }
                
                // Check soft limits before initiating slew.
                // Canonical convention: axis1 = altitude(-like) → limited; axis2 =
                // azimuth(-like) → wraps, so its configured limits do not apply.
                if (config_.safety_config.soft_limits_enabled) {
                    const double ha_gear_lim2 = haGear();
                    const double dec_gear_lim2 = decGear();
                    // axis1_target_ is in RAW servo degrees (altitude*gear - home_offset)
                    // → add the home offset back before the telescope-degree comparison.
                    double telescope_axis1 = (axis1_target_ + home_offset_axis1_) / ha_gear_lim2;
                    double telescope_axis2 = (axis2_target_ + home_offset_axis2_) / dec_gear_lim2;
                    const bool limit_violation =
                        targetExceedsSoftLimits(telescope_axis1, telescope_axis2);
                    if (limit_violation) {
                        MOUNT_LOG_WARN("SlewToHorizontal target exceeds soft limits: "
                                 "telescope axis1={:.1f}°, axis2={:.1f}° | limits=({:.1f},{:.1f})/({:.1f},{:.1f})",
                                 telescope_axis1, telescope_axis2,
                                 config_.safety_config.soft_limit_axis1_min, config_.safety_config.soft_limit_axis1_max,
                                 config_.safety_config.soft_limit_axis2_min, config_.safety_config.soft_limit_axis2_max);
                        state_ = MountStatus::State::IDLE;
                        return false;  // callback skipped: no state change from caller's perspective
                    }
                }

                // P2.7: full slew diagnostic — requested vs resolved target.
                MOUNT_LOG_INFO("slewToHorizontal resolved: axis1_target={:.2f}° axis2_target={:.2f}° "
                               "(servo) | current=({:.2f}°, {:.2f}°)",
                               axis1_target_, axis2_target_, axis1_position_, axis2_position_);

                meridian_flip_in_progress_ = false;
                meridian_flip_pending_ = false;
                meridian_flipped_ = false;
                state_ = MountStatus::State::SLEWING;
            }  // state_mutex_ released
            
            // Notify status callback outside state_mutex_ lock
            notifyStatusChanged();  // IDLE → SLEWING
            
            bool motion_start_failure = false;
            const double SLEW_VELOCITY = config_.mount_config.max_slew_rate;
            const double SLEW_ACCELERATION = config_.mount_config.slew_acceleration;
            
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                // HAL path: use MotorControl::setPosition() for position mode slewing
                bool axis1_ok = hal_axis1_motor_->setPosition(axis1_target_, SLEW_VELOCITY, SLEW_ACCELERATION);
                bool axis2_ok = hal_axis2_motor_->setPosition(axis2_target_, SLEW_VELOCITY, SLEW_ACCELERATION);
                
                if (!axis1_ok || !axis2_ok) {
                    motion_start_failure = true;
                    {
                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                        state_ = MountStatus::State::IDLE;
                    }
                    // SLEWING → IDLE due to HAL motor failure, notify outside lock
                    notifyStatusChanged();
                }
            }
            
            if (motion_start_failure) {
                return false;
            }
            
            // Compute a slew watchdog timeout for the real-hardware paths below.
            // See slewToEquatorial() for the rationale (prevents monitoring-thread hang
            // if the mount never reaches the target).
            double slew_timeout_s = 120.0;
            if (SLEW_VELOCITY > 0.0) {
                double dist1 = std::abs(axis1_target_ - axis1_position_);
                double dist2 = std::abs(axis2_target_ - axis2_position_);
                double max_dist = std::max(dist1, dist2);
                double est_s = max_dist / SLEW_VELOCITY;
                slew_timeout_s = std::max(60.0, est_s * 3.0 + 60.0);
            }
            
            work_thread_ = std::thread([this, slew_timeout_s]() {
                runSlewMonitor(slew_timeout_s);
            });
        }  // end thread_mutex_ scope
        
        return true;
    }
    
    // ── Split tracking loop: command snapshot + communication (io) threads ──
    // The computational loop publishes a TrackingCommand snapshot; the io writer
    // thread emits it to the drives at io_update_hz while the io reader thread
    // gathers hardware telemetry into TrackingTelemetry. See
    // docs/pl/propozycja_podzialu_watku_sledzenia.md (§3–§16).
    struct TrackingCommand {
        uint64_t seq{0};
        bool     velocity_mode{false};
        bool     flip_pending{false};
        bool     pos_update_pending{false};
        bool     stop_motors{false};
        double   rate1{0.0}, rate2{0.0};
        double   accel{0.0};
        double   pos1{0.0}, pos2{0.0}, pos_vel{0.0}, pos_vel2{0.0};
        double   flip1{0.0}, flip2{0.0};
    };

    // Produced by the io reader thread, consumed by the computational loop.
    struct TrackingTelemetry {
        double   pos1{0.0}, pos2{0.0};   // actual positions (deg servo)
        double   vel1{0.0}, vel2{0.0};   // actual velocities
        bool     motor_enabled[2]{false, false};
        bool     motor_fault[2]{false, false};
        int      safety_state{0};        // hal::SafetyStatus::State
        std::string safety_message;      // human-readable safety state
        double   temperature{20.0}, pressure{1013.25}, humidity{0.5};
        bool     valid{false};
    };

    void publishVelocityCommand(double r1, double r2, double accel) {
        std::unique_lock<std::shared_mutex> lk(command_mutex_);
        tracking_command_.seq++;
        tracking_command_.velocity_mode = true;
        tracking_command_.rate1 = r1;
        tracking_command_.rate2 = r2;
        tracking_command_.accel = accel;
    }

    void publishPositionCommand(double p1, double p2, double pos_vel1, double pos_vel2) {
        std::unique_lock<std::shared_mutex> lk(command_mutex_);
        tracking_command_.seq++;
        tracking_command_.velocity_mode = false;
        tracking_command_.pos_update_pending = true;
        tracking_command_.pos1 = p1;
        tracking_command_.pos2 = p2;
        tracking_command_.pos_vel = pos_vel1;
        tracking_command_.pos_vel2 = pos_vel2;
    }

    void publishFlipCommand(double f1, double f2) {
        std::unique_lock<std::shared_mutex> lk(command_mutex_);
        tracking_command_.seq++;
        tracking_command_.flip_pending = true;
        tracking_command_.flip1 = f1;
        tracking_command_.flip2 = f2;
        // Drop any queued position update: the io writer emits pos_update_pending
        // on the tick AFTER the flip, and without this clear it would re-emit the
        // stale PRE-FLIP tracking target, cancelling the flip and sending the
        // drive back where it came from (observed: flip moved ~9° then froze, then
        // timed out after 120 s).
        tracking_command_.pos_update_pending = false;
    }

    // Latch the stop_motors flag so the io writer halts the drives and never
    // re-emits a stale velocity/position command.  Called on any abnormal exit
    // of the computational loop (ERROR) and on emergency stop.  Re-armed (cleared)
    // only on the next startTracking() by resetting the whole snapshot.
    void publishStop() {
        std::unique_lock<std::shared_mutex> lk(command_mutex_);
        tracking_command_.seq++;
        tracking_command_.stop_motors = true;
    }

    // Communication (command ticker) thread: consumes the latest TrackingCommand
    // snapshot and emits it to the drives at io_update_hz, independently of the
    // (slower) computational loop. Best-effort SCHED_FIFO promotion.
    void trackingIoWriterLoop() {
        // The command (sending) communication thread runs as a best-effort
        // SCHED_FIFO realtime thread: it must emit RPDO2 at a steady io_update_hz,
        // so a delayed wake-up directly degrades drive smoothness.  Promotion is
        // attempted as the first statement (before any sleep/iteration) and falls
        // back harmlessly to CFS when the process lacks CAP_SYS_NICE or a
        // sufficient RLIMIT_RTPRIO.
        if (config_.tracking_config.io_realtime) {
            const int prio = config_.tracking_config.io_realtime_priority;
            std::string rt_err;
            if (utils::setCurrentThreadRealtime(prio, &rt_err)) {
                MOUNT_LOG_INFO("io writer thread: SCHED_FIFO priority {} enabled", prio);
            } else {
                MOUNT_LOG_WARN("io writer thread: SCHED_FIFO promotion failed ({}); "
                               "continuing on CFS — grant CAP_SYS_NICE or raise "
                               "RLIMIT_RTPRIO for deterministic command emission",
                               rt_err);
            }
            // Lock the address space so the first touch of a page cannot inject a
            // page-fault latency spike into the realtime command loop.
            if (!utils::lockMemory()) {
                MOUNT_LOG_DEBUG("io writer thread: mlockall() failed; page faults may "
                                "add jitter under a tight RLIMIT_MEMLOCK");
            }
        }
        utils::setCurrentThreadName("track-io");
        const int hz = std::max(1, config_.tracking_config.io_update_hz);
        const auto period = std::chrono::microseconds(1000000 / hz);
        uint64_t last_pos_seq = 0;
        bool stop_latched = false;
        while (true) {
            std::this_thread::sleep_for(period);

            // Read the freshest snapshot BEFORE the exit check so a latched
            // stop_motors (published by the calc loop on an ERROR exit, or by an
            // emergency stop) is always honoured — even if tracking_active_ /
            // io_active_ were cleared in the same instant.  This closes the race
            // in which a stale velocity command could otherwise be re-emitted
            // after the drives were stopped.
            TrackingCommand cmd;
            {
                std::shared_lock<std::shared_mutex> lk(command_mutex_);
                cmd = tracking_command_;
            }

            if (cmd.stop_motors) {
                if (!stop_latched) {
                    // Stop the drives exactly once, then idle until the loop is
                    // signalled to exit.  Avoids spamming blocking HAL stop()
                    // calls every tick while a latched stop is in effect.
                    stop_latched = true;
                    if (hal_axis1_motor_) hal_axis1_motor_->stop();
                    if (hal_axis2_motor_) hal_axis2_motor_->stop();
                }
                if (!io_active_ || !tracking_active_) break;
                continue;
            }

            if (!io_active_ || !tracking_active_) break;

            if (cmd.flip_pending) {
                bool flip_ok1 = false, flip_ok2 = false;
                try {
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        flip_ok1 = hal_axis1_motor_->setPosition(cmd.flip1,
                            config_.mount_config.max_slew_rate, config_.mount_config.slew_acceleration);
                        flip_ok2 = hal_axis2_motor_->setPosition(cmd.flip2,
                            config_.mount_config.max_slew_rate, config_.mount_config.slew_acceleration);
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("io thread: flip target error: {}", e.what());
                }
                if (!flip_ok1 || !flip_ok2) {
                    MOUNT_LOG_WARN("io thread: flip command FAILED (axis1_ok={} axis2_ok={} "
                                   "flip1={:.2f}° flip2={:.2f}° vel={:.1f}°/s) — "
                                   "the drive may be executing a stale target",
                                   flip_ok1, flip_ok2, cmd.flip1, cmd.flip2,
                                   config_.mount_config.max_slew_rate);
                } else {
                    MOUNT_LOG_INFO("io thread: flip targets sent to drive (axis1={:.2f}°, axis2={:.2f}°)",
                                   cmd.flip1, cmd.flip2);
                }
                std::unique_lock<std::shared_mutex> lk(command_mutex_);
                if (tracking_command_.seq == cmd.seq) tracking_command_.flip_pending = false;
                continue;
            }
            if (cmd.velocity_mode) {
                // Re-emit the current velocity every tick (fire-and-forget PDO when
                // the fast path is enabled) for a uniform command cadence.
                try {
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        hal_axis1_motor_->setVelocity(cmd.rate1, cmd.accel);
                        hal_axis2_motor_->setVelocity(cmd.rate2, cmd.accel);
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("io thread: velocity command error: {}", e.what());
                }
            } else if (cmd.pos_update_pending && cmd.seq != last_pos_seq) {
                try {
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        const bool ok1 = hal_axis1_motor_->setPosition(cmd.pos1, cmd.pos_vel,
                                                      config_.mount_config.tracking_acceleration);
                        const bool ok2 = hal_axis2_motor_->setPosition(cmd.pos2, cmd.pos_vel2,
                                                      config_.mount_config.tracking_acceleration);
                        if (!ok1 || !ok2) {
                            MOUNT_LOG_WARN("io thread: position command FAILED "
                                           "(axis1_ok={} axis2_ok={} pos1={:.2f}° "
                                           "pos2={:.2f}° vel1={:.2f} vel2={:.2f}°/s) — "
                                           "the drive may be executing a stale target",
                                           ok1, ok2, cmd.pos1, cmd.pos2, cmd.pos_vel, cmd.pos_vel2);
                        }
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("io thread: position command error: {}", e.what());
                }
                last_pos_seq = cmd.seq;
                std::unique_lock<std::shared_mutex> lk(command_mutex_);
                if (tracking_command_.seq == cmd.seq) tracking_command_.pos_update_pending = false;
            }
        }
    }

    // Telemetry (reader) thread: gathers hardware telemetry — positions and
    // velocities from the HAL cache (no blocking CAN transaction on the PDO fast
    // path), safety-monitor status (with decimation) and environmental sensors
    // (with decimation) — and publishes a TrackingTelemetry snapshot that the
    // computational loop consumes. Kept separate from the writer ticker so a
    // slow sensor/SDO read cannot delay command emission. Normal (CFS) priority.
    void trackingIoReaderLoop() {
        utils::setCurrentThreadName("track-read");
        const int hz = std::max(1, config_.tracking_config.io_update_hz);
        const auto period = std::chrono::microseconds(1000000 / hz);
        const int sensor_decim = std::max(1, config_.tracking_config.telemetry_decimation);
        const int safety_decim = std::max(1, config_.tracking_config.safety_check_decimation);
        uint64_t iter = 0;
        while (io_active_ && tracking_active_) {
            std::this_thread::sleep_for(period);
            if (!io_active_ || !tracking_active_) break;

            // Start from the previous snapshot so decimated fields (safety,
            // sensors) retain their last known value between reads.
            TrackingTelemetry tel;
            {
                std::shared_lock<std::shared_mutex> tlk(telemetry_mutex_);
                tel = tracking_telemetry_;
            }

            // Positions/velocities: HAL cache reads only (no SDO round-trip).
            try {
                if (hal_axis1_motor_) {
                    tel.pos1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                    tel.vel1 = hal_axis1_motor_->getActualVelocity();
                    tel.motor_enabled[0] = hal_axis1_motor_->isEnabled();
                    tel.motor_fault[0] = hal_axis1_motor_->inErrorState();
                }
                if (hal_axis2_motor_) {
                    tel.pos2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                    tel.vel2 = hal_axis2_motor_->getActualVelocity();
                    tel.motor_enabled[1] = hal_axis2_motor_->isEnabled();
                    tel.motor_fault[1] = hal_axis2_motor_->inErrorState();
                }
            } catch (const std::exception& e) {
                MOUNT_LOG_DEBUG("io reader: motor telemetry error: {}", e.what());
            }

            // Safety monitor with decimation (may block on SDO for some HALs).
            if (hal_safety_monitor_ && (iter % safety_decim == 0)) {
                try {
                    auto safety_status = hal_safety_monitor_->getStatus();
                    tel.safety_state = static_cast<int>(safety_status.overall_state);
                    std::string smsg = safety_status.getStateString();
                    for (int ax = 0; ax < 3; ++ax) {
                        if (!safety_status.axes_status[ax].error_message.empty()) {
                            smsg += " | axis" + std::to_string(ax) + ": " +
                                    safety_status.axes_status[ax].error_message;
                        }
                    }
                    tel.safety_message = smsg;
                    hal_safety_monitor_->checkLimits(0);
                    hal_safety_monitor_->checkLimits(1);
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("io reader: HAL safety monitor error: {}", e.what());
                }
            }

            // Environmental sensors with decimation.  Publish into env_* (guarded
            // by env_mutex_) so existing status consumers keep working unchanged,
            // and mirror the values into the telemetry snapshot.
            if (hal_sensor_interface_ && hal_sensor_interface_->isInitialized() &&
                (iter % sensor_decim == 0)) {
                try {
                    auto readings = hal_sensor_interface_->readAll();
                    std::lock_guard<std::shared_mutex> env_lock(*env_mutex_);
                    for (const auto& reading : readings) {
                        if (!reading.valid) continue;
                        switch (reading.type) {
                            case hal::SensorType::TEMPERATURE:
                                env_temperature_ = reading.value; tel.temperature = reading.value; break;
                            case hal::SensorType::PRESSURE:
                                env_pressure_ = reading.value; tel.pressure = reading.value; break;
                            case hal::SensorType::HUMIDITY:
                                env_humidity_ = reading.value; tel.humidity = reading.value; break;
                            default:
                                break;
                        }
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_DEBUG("io reader: HAL sensor read error: {}", e.what());
                }
            }

            tel.valid = true;
            {
                std::unique_lock<std::shared_mutex> tlk(telemetry_mutex_);
                tracking_telemetry_ = tel;
            }
            ++iter;
        }
    }

    bool startTracking(double ra, double dec, config::TrackingMode mode,
                       double customRateRaArcsecPerSec = 0.0,
                       double customRateDecArcsecPerSec = 0.0) {
        // Cancel any pending deferred restart before taking start_tracking_mutex_
        // (the supervisor may be inside startTracking() and hold that lock; waiting
        // for it here, before acquiring the lock, avoids a lock-order inversion).
        // Self-cancellation from the supervisor thread skips the wait.
        cancelAutoRestart(/*wait_for_in_flight=*/true);

        // Serialize concurrent startTracking invocations. INDI reaches this
        // method from two independent paths at once — the auto-track watcher
        // spawned by scheduleAutoTrackAfterSlew() after a Goto, and
        // SetTrackEnabled→TrackObject. Two overlapping sessions reassign the
        // still-joinable io_writer/io_reader/work threads in the split-loop
        // block below; std::thread move-assignment on a joinable thread calls
        // std::terminate ("terminate called without an active exception").
        // Holding the lock for the whole operation (including the pre-tracking
        // slew wait) makes a concurrent call wait instead of interleaving.
        // recursive_mutex: notifyStatusChanged() below invokes the status
        // callback while the lock is held, and that callback may re-enter the
        // controller on the same thread.
        std::lock_guard<std::recursive_mutex> start_tracking_lock(start_tracking_mutex_);

        // Reject non-finite coordinates to prevent infinite loops in HA normalization
        if (!std::isfinite(ra) || !std::isfinite(dec)) {
            return false;
        }

        // Reject out-of-range Dec early for equatorial/CASUAL mounts (where
        // 'dec' is the astronomical declination [-90°, 90°]).  The Web UI proxy
        // validates Dec, but INDI and other gRPC clients reach TrackObject
        // directly; an invalid astronomical Dec would otherwise resolve to a
        // servo target exceeding the Dec soft limits (the "axis2=134°" symptom).
        // For ALT_AZ mounts the second argument is the AZIMUTH-like axis in
        // [0°, 360°) (the caller passes altitude as 'ra' and azimuth as 'dec'),
        // so it must NOT be constrained to [-90°, 90°].
        if ((config_.mount_config.mount_type == config::MountType::EQUATORIAL ||
             config_.mount_config.mount_type == config::MountType::CASUAL) &&
            (dec < -90.0 || dec > 90.0)) {
            MOUNT_LOG_ERROR("startTracking: rejecting invalid Dec={:.4f}° "
                            "(expected [-90, 90]); RA={:.6f}h",
                            dec, ra);
            return false;
        }

        if (motionRequiresHome()) {
            MOUNT_LOG_ERROR("startTracking rejected: mount not homed. Perform Home "
                            "before tracking — the CANopen drive counter has not been "
                            "zeroed, so an absolute move would send the axis far from "
                            "the physical position.");
            return false;
        }
        
        // Quick state check WITHOUT joining the work thread first.
        // If a slew/park is in progress, reject immediately rather than
        // waiting for it to complete (preserves original behavior). If the
        // mount is currently TRACKING, allow the re-target: the running
        // tracking loop is stopped below so the mount can move to the new
        // object ("Slew and Track" while already tracking).
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            if (state_ == MountStatus::State::SLEWING ||
                state_ == MountStatus::State::PARKING) {
                MOUNT_LOG_WARN("startTracking rejected: mount is SLEWING/PARKING "
                               "(state={}) — move in progress",
                               static_cast<int>(state_));
                return false;  // Move in progress
            }
            if (state_ == MountStatus::State::UNINITIALIZED || state_ == MountStatus::State::ERROR) {
                MOUNT_LOG_WARN("startTracking rejected: mount is UNINITIALIZED/ERROR "
                               "(state={})",
                               static_cast<int>(state_));
                return false;
            }
        }
        
        // Stop any running tracking loop and return to IDLE so the new target
        // can be applied.  stop() is idempotent: it sets tracking_active_ = false,
        // synchronously joins the tracking thread and stops the HAL motors.
        // This makes re-targeting possible while already in TRACKING state
        // (previously the code returned false — "Already moving").
        stop();

        // Re-arm the drives with a verified CiA 402 enable sequence so the
        // subsequent setPosition()/setVelocity() lands on a drive that is
        // confirmed "Operation enabled" — the shutdown above left it in
        // "Ready to switch on", and the PDO fast path's back-to-back
        // enable + "new setpoint" frames would otherwise race the transition
        // (STMP42SXI latches "set-point acknowledge" bit12 and faults).
        if (hal_axis1_motor_) hal_axis1_motor_->reenable();
        if (hal_axis2_motor_) hal_axis2_motor_->reenable();
        
        // Join any previous work thread WITHOUT holding state_mutex_.
        // This avoids deadlock: if we held state_mutex_, a running work thread
        // would block on state_mutex_ while we block on joinWorkThread().
        joinWorkThread();

        // Sync axis1/2_position_ from the physical drive now that tracking has
        // stopped.  Without this, a re-target issued immediately after stop()
        // would compute the shortest-path HA/Dec from the last internal
        // (integrated) position instead of the true physical position.
        refreshPositionsFromHAL();
        
        double axis1_tracking_rate = 0.0;  // deg/s
        double axis2_tracking_rate = 0.0;  // deg/s
        
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            
            // Re-check state after join (another thread may have started a move)
            if (state_ == MountStatus::State::UNINITIALIZED || state_ == MountStatus::State::ERROR) {
                MOUNT_LOG_WARN("startTracking rejected after join: mount is "
                               "UNINITIALIZED/ERROR (state={})",
                               static_cast<int>(state_));
                return false;
            }
            if (state_ == MountStatus::State::SLEWING || state_ == MountStatus::State::PARKING) {
                MOUNT_LOG_WARN("startTracking rejected after join: mount is "
                               "SLEWING/PARKING (state={}) — move started between "
                               "quick check and join",
                               static_cast<int>(state_));
                return false;  // Move started between quick check and join
            }
            
            // For equatorial mounts, axis1 tracks Hour Angle (HA = LST - RA).
            // For CASUAL mounts, RA/Dec is converted to mount-frame alt/az via orientation quaternion.
            // For Alt-Az mounts, axis1 = altitude, axis2 = azimuth (caller passes
            // altitude as 'ra' and azimuth as 'dec').
            if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
                double ha_hours = lst - ra;
                // Normalize HA to [-12, 12] hours
                // Note: finite inputs guarantee finite ha_hours, so no inf-loop risk
                while (ha_hours > 12.0) ha_hours -= 24.0;
                while (ha_hours < -12.0) ha_hours += 24.0;
                
                // Convert celestial HA/Dec to servo/motor degrees by multiplying
                // by gear_ratio. The CANopen drive expects position targets in
                // servo degrees (not telescope degrees), so the celestial target
                // must be scaled up by the gear reduction ratio.
                const double ha_gear = config_.mount_config.ha_axis_params.gear_ratio;
                const double dec_gear = config_.mount_config.dec_axis_params.gear_ratio;

                // Choose the HA equivalent (mod 24h) closest to the current RA
                // axis position so re-targeting never commands a full 360° RA
                // rotation for a target just across the meridian.
                const double ha_gear_safe = ha_gear > 0.0 ? ha_gear : 360.0;
                // axis1_position_ is already in the home-offset-adjusted
                // (telescope) reference: refreshPositionsFromHAL() stores
                // pos_drive + home_offset_axis1_ there. Do NOT add the home
                // offset again.
                const double current_ha_hours =
                    axis1_position_ / (ha_gear_safe * 15.0);
                // P0-2: cable-wrap-aware equivalent selection (see the helper).
                auto preferLowWindingHa = [&](double h) -> double {
                    if (!config_.safety_config.soft_limits_enabled) return h;
                    const double max_w =
                        (config_.safety_config.max_winding_axis1_degrees > 0.0)
                            ? config_.safety_config.max_winding_axis1_degrees : 180.0;
                    const double chosen = preferLowWindingEquivalent(
                        h * 15.0, current_ha_hours * 15.0, 360.0,
                        config_.safety_config.soft_limit_axis1_min,
                        config_.safety_config.soft_limit_axis1_max, max_w);
                    return chosen / 15.0;
                };
                double ha_delta = ha_hours - current_ha_hours;
                while (ha_delta > 12.0) ha_delta -= 24.0;
                while (ha_delta < -12.0) ha_delta += 24.0;
                ha_hours = current_ha_hours + ha_delta;
                {
                    const double preferred = preferLowWindingHa(ha_hours);
                    if (std::abs(preferred - ha_hours) > 1e-6) {
                        MOUNT_LOG_INFO("startTracking: HA {:.2f}° leaves too little cable headroom "
                                       "— using low-winding equivalent {:.2f}°",
                                       ha_hours * 15.0, preferred * 15.0);
                        ha_hours = preferred;
                    }
                }

                // Use TPOINT model to correct the mount position for systematic errors.
                // computeTPointMountTarget() inverts the fitted model with a
                // fixed-point iteration anchored to the target's LST frame.  The old
                // predictMountPosition() call passed the target as the *observed*
                // position, degenerating to HA≈0 for constant index-error models —
                // which made tracking slew to the meridian at high speed ("axes spin
                // after calibration" symptom).
                bool tpoint_target_valid = false;
                if (tpoint_calibrated_) {
                    double mount_ha = 0.0, mount_dec = 0.0;
                    const bool tpoint_ok =
                        computeTPointMountTarget(ra, dec, lst, mount_ha, mount_dec);
                    if (tpoint_ok && std::isfinite(mount_ha) && std::isfinite(mount_dec)) {
                        // Same shortest-path selection for the TPOINT-corrected HA.
                        double tpoint_delta = mount_ha - current_ha_hours;
                        while (tpoint_delta > 12.0) tpoint_delta -= 24.0;
                        while (tpoint_delta < -12.0) tpoint_delta += 24.0;
                        mount_ha = current_ha_hours + tpoint_delta;
                        {
                            const double preferred = preferLowWindingHa(mount_ha);
                            if (std::abs(preferred - mount_ha) > 1e-6) {
                                MOUNT_LOG_INFO("startTracking: TPOINT HA {:.2f}° leaves too little cable "
                                               "headroom — using low-winding equivalent {:.2f}°",
                                               mount_ha * 15.0, preferred * 15.0);
                                mount_ha = preferred;
                            }
                        }
                        axis1_target_ = mount_ha * 15.0 * ha_gear - home_offset_axis1_;  // Convert hours→degrees→servo degrees, adjust for Home offset
                        // TPOINT returns a folded astronomical Dec; resolve it to the
                        // pier-side equivalent nearest the current physical Dec axis,
                        // otherwise the target can land ~180° (opposite pier) from the
                        // drive and the Dec axis chases it at max slew rate.
                        const double dec_gear_safe_tp2 = dec_gear > 0.0 ? dec_gear : 360.0;
                        mount_dec = resolveDecTarget(mount_dec, axis2_position_ / dec_gear_safe_tp2);
                        axis2_target_ = mount_dec * dec_gear - home_offset_axis2_;
                        // Store the TPOINT-corrected target for the tracking loop.
                        // The tracking loop computes HA = LST - RA, so store an
                        // effective RA whose HA at the current LST equals the
                        // TPOINT-corrected mount HA: RA_effective = LST - mount_ha.
                        // Storing mount_ha directly (as the previous code did) made
                        // the tracking loop compute HA = LST - mount_ha, which is a
                        // different sky position and caused uncontrolled RA motion.
                        double effective_ra = lst - mount_ha;
                        effective_ra = std::fmod(effective_ra, 24.0);
                        if (effective_ra < 0.0) effective_ra += 24.0;
                        tracking_target_ra_hours_ = effective_ra;
                        tracking_target_dec_deg_ = mount_dec;
                        tpoint_target_valid = true;
                    } else {
                        MOUNT_LOG_WARN("startTracking: TPOINT target inversion failed "
                                       "(ok={}, HA={:.4f}, Dec={:.4f}); "
                                       "falling back to uncorrected target",
                                       tpoint_ok, mount_ha, mount_dec);
                    }
                }
                if (!tpoint_target_valid) {
                    axis1_target_ = ha_hours * 15.0 * ha_gear - home_offset_axis1_;  // Convert hours→degrees→servo degrees, adjust for Home offset
                    // Resolve the Dec target to the pier-side equivalent nearest
                    // to the current physical Dec axis position (see
                    // resolveDecTarget()), so "track current position" does not
                    // drive the Dec axis 60–180° (or a full 360°) away.
                    const double dec_gear_safe_st = dec_gear > 0.0 ? dec_gear : 360.0;
                    const double cur_dec_tel_st = axis2_position_ / dec_gear_safe_st;
                    axis2_target_ = resolveDecTarget(dec, cur_dec_tel_st) * dec_gear_safe_st - home_offset_axis2_;
                    // Store an RA target consistent with the wrapped HA chosen
                    // above (ha_hours = shortest-path equivalent).  Storing the
                    // raw 'ra' here can differ from that HA by 12h for targets
                    // near the celestial pole (RA degenerate), which made the
                    // tracking loop command a 180° HA swing after the slew.
                    double effective_ra_st = lst - ha_hours;
                    effective_ra_st = std::fmod(effective_ra_st, 24.0);
                    if (effective_ra_st < 0.0) effective_ra_st += 24.0;
                    tracking_target_ra_hours_ = effective_ra_st;
                    tracking_target_dec_deg_ = dec;
                }
            } else if (config_.mount_config.mount_type == config::MountType::CASUAL) {
                // Convert RA/Dec to mount-frame alt/az using the orientation quaternion.
                // equatorialToMountOrientation returns telescope/mount-frame degrees;
                // multiply by gear_ratio to convert to servo degrees for CANopen.
                double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                auto [mount_alt, mount_az] = astro_calc_->equatorialToMountOrientation(
                    ra, dec, jd, mount_orientation_.quaternion,
                    config_.mount_config.axis_convention);
                const double ha_gear_cas = config_.mount_config.ha_axis_params.gear_ratio;
                const double dec_gear_cas = config_.mount_config.dec_axis_params.gear_ratio;
                if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                    // axis1 = hour-angle-like (θ2): periodic → shortest-path wrap.
                    double full_turn_a1_cas = 360.0 * ha_gear_cas;
                    double raw_a1_cas = mount_alt * ha_gear_cas - home_offset_axis1_;
                    axis1_target_ = wrapShortestPath(raw_a1_cas, axis1_position_ - home_offset_axis1_, full_turn_a1_cas);
                    // axis2 = declination-like (θ1): resolve to nearest pier-side equivalent.
                    const double dec_gear_safe_cas = dec_gear_cas > 0.0 ? dec_gear_cas : 360.0;
                    axis2_target_ = resolveDecTarget(mount_az, axis2_position_ / dec_gear_safe_cas) * dec_gear_safe_cas - home_offset_axis2_;
                } else {
                    // ALT_AZ_LIKE: axis1 = altitude-like (no wrapping), axis2 = azimuth-like (shortest path).
                    axis1_target_ = mount_alt * ha_gear_cas - home_offset_axis1_;
                    double full_turn_cas = 360.0 * dec_gear_cas;
                    double raw_az_cas = mount_az * dec_gear_cas - home_offset_axis2_;
                    axis2_target_ = wrapShortestPath(raw_az_cas, axis2_position_ - home_offset_axis2_, full_turn_cas);
                }
                // Store the celestial target so the tracking loop can re-anchor
                // the mount to the true sky position each update (closed loop),
                // instead of relying only on open-loop rate integration.
                tracking_target_ra_hours_ = ra;
                tracking_target_dec_deg_ = dec;
            } else {  // ALT_AZ
                // axis1 = altitude, axis2 = azimuth — convert telescope degrees → servo degrees
                const double ha_gear_az = config_.mount_config.ha_axis_params.gear_ratio;
                const double dec_gear_az = config_.mount_config.dec_axis_params.gear_ratio;
                axis1_target_ = ra * ha_gear_az - home_offset_axis1_;  // altitude → axis1 servo (no wrapping)
                
                // Azimuth axis (axis2 for ALT_AZ): find target nearest to current position
                double full_turn_az = 360.0 * dec_gear_az;
                double raw_az_eq = dec * dec_gear_az - home_offset_axis2_;
                axis2_target_ = wrapShortestPath(raw_az_eq, axis2_position_ - home_offset_axis2_, full_turn_az);  // shortest path to azimuth target

                // Derive and store the equatorial target so the tracking loop can
                // re-anchor the mount to the true sky position each update (closed
                // loop) instead of advancing the alt/az target open-loop.  The
                // caller passes altitude as 'ra' and azimuth as 'dec'; those are
                // treated as TRUE horizontal coordinates (no refraction — the
                // tracking loop applies refraction as a separate position
                // correction).
                double jd_az_tgt = core::AstronomicalCalculations::getCurrentJulianDate();
                auto eq_az = astro_calc_->horizontalToEquatorial(
                    ra, dec, jd_az_tgt, false);
                if (std::isfinite(eq_az.first) && std::isfinite(eq_az.second)) {
                    tracking_target_ra_hours_ = eq_az.first;
                    tracking_target_dec_deg_ = eq_az.second;
                }
            }

            // Periodic HA-like axis1 (EQUATORIAL, and CASUAL in EQUATORIAL_LIKE
            // convention): the tracked target is anchored to the current
            // multi-turn drive coordinate, so it can land a whole turn outside
            // the cable-wrap limits while the same sky direction lies inside
            // them.  Retarget to that in-limit equivalent instead of rejecting
            // the track — the auto-bootstrap per-star TrackObject hits this
            // after a long star sequence has accumulated the HA coordinate near
            // a limit.
            if (config_.safety_config.soft_limits_enabled &&
                (config_.mount_config.mount_type == config::MountType::EQUATORIAL ||
                 (config_.mount_config.mount_type == config::MountType::CASUAL &&
                  config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE))) {
                const double ha_gear_rt = haGear();
                const double tel1 = (axis1_target_ + home_offset_axis1_) / ha_gear_rt;
                const double retargeted = retargetPeriodicAxisWithinLimits(
                    tel1, tel1 - axis1_position_ / ha_gear_rt, 360.0,
                    config_.safety_config.soft_limit_axis1_min,
                    config_.safety_config.soft_limit_axis1_max);
                if (retargeted != tel1) {
                    MOUNT_LOG_INFO("startTracking: HA target {:.2f}° is outside the "
                                   "soft limits; using in-limit equivalent {:.2f}°",
                                   tel1, retargeted);
                    axis1_target_ = retargeted * ha_gear_rt - home_offset_axis1_;
                }
            }

            // Check soft limits before starting tracking (unified policy:
            // axis1 = altitude/HA/Dec → limited; axis2 = azimuth-like → not limited).
            if (config_.safety_config.soft_limits_enabled) {
                const double ha_gear_lim3 = haGear();
                const double dec_gear_lim3 = decGear();
                // axisN_target_ is stored in RAW servo degrees (home offset already
                // subtracted: target = telescope*gear - home_offset).  Add the home
                // offset back before dividing by gear_ratio so the soft-limit check
                // compares against the actual telescope coordinate.
                double telescope_axis1 = (axis1_target_ + home_offset_axis1_) / ha_gear_lim3;
                double telescope_axis2 = (axis2_target_ + home_offset_axis2_) / dec_gear_lim3;
                // Diagnostic: the status API reports HA modulo 360°, while the
                // limits apply to this unwrapped, home-referenced cable angle.
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    const double ha_tel_deg = axis1_position_ / ha_gear_lim3;
                    MOUNT_LOG_INFO("Tracking start: unwrapped HA coordinate={:.2f}° "
                                   "(limits {:.1f}°..{:.1f}°; status displays mod 360°)",
                                   ha_tel_deg,
                                   config_.safety_config.soft_limit_axis1_min,
                                   config_.safety_config.soft_limit_axis1_max);
                    // P0-3: starting a session that already sits at/over the flip
                    // trigger means the first tracking iteration will immediately
                    // arm a flip (or, for a near-pole target, be suppressed and
                    // wind into the no-flip stop).  Tell the operator up front.
                    const double max_w =
                        (config_.safety_config.max_winding_axis1_degrees > 0.0)
                            ? config_.safety_config.max_winding_axis1_degrees : 180.0;
                    if (std::abs(ha_tel_deg) >= max_w) {
                        MOUNT_LOG_WARN("Tracking start: HA winding {:.1f}° already exceeds the "
                                       "flip trigger {:.1f}° — a meridian flip will be requested "
                                       "immediately (or tracking will stop before the {:.1f}° soft "
                                       "limit if the target cannot be flipped)",
                                       ha_tel_deg, max_w,
                                       (ha_tel_deg >= 0.0)
                                           ? config_.safety_config.soft_limit_axis1_max
                                           : -config_.safety_config.soft_limit_axis1_min);
                    }
                }
                const bool limit_violation =
                    targetExceedsSoftLimits(telescope_axis1, telescope_axis2);
                if (limit_violation) {
                    MOUNT_LOG_WARN("StartTracking target exceeds soft limits: "
                             "telescope axis1={:.1f}°, axis2={:.1f}° | limits=({:.1f},{:.1f})/({:.1f},{:.1f})",
                             telescope_axis1, telescope_axis2,
                             config_.safety_config.soft_limit_axis1_min, config_.safety_config.soft_limit_axis1_max,
                             config_.safety_config.soft_limit_axis2_min, config_.safety_config.soft_limit_axis2_max);
                    return false;
                }
            }
            
            // Calculate tracking rates based on mode.
            // All rates are in SERVO degrees/second — the rates are applied
            // directly to axis1_position_ (servo position), so they must be
            // multiplied by the gear ratio to convert from celestial
            // (telescope-axis) rates to servo-motor rates.
            //
            // Celestial rates:
            //   Sidereal: 360° / 86164.0905 s = 0.004178074 °/s (telescope)
            //   Solar:    360° / 86400 s      = 0.004167 °/s (telescope)
            //   Lunar:    ~14.685 "/s         = 0.004079 °/s (telescope)
            //
            // With gear_ratio G, the servo must move G× faster.
            if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                // Unified rate determination — EQUATORIAL is the constant-Jacobian
                // case of core::MountKinematics::trackingRates() (see
                // docs/pl/wyznaczanie_predkosci_sledzenia.md §4–§5).
                const core::TrackingRates rates = trackingRatesFor(
                    mode, 0.0, 0.0,
                    customRateRaArcsecPerSec, customRateDecArcsecPerSec);
                axis1_tracking_rate = rates.axis1;
                axis2_tracking_rate = rates.axis2;
            } else {  // CASUAL or ALT_AZ
                // Rates are computed dynamically in the tracking loop based on
                // current altitude/azimuth position. The mode (SIDEREAL/SOLAR/LUNAR)
                // determines ω scaling in the rate equations.
                axis1_tracking_rate = 0.0;
                axis2_tracking_rate = 0.0;
            }
            
            axis1_rate_ = axis1_tracking_rate;
            axis2_rate_ = axis2_tracking_rate;
            
            // A fresh tracking start is never mid-flip: clear the in-progress /
            // pending flags so a stale interrupted flip cannot block the trigger
            // or leave the UI stuck on "flip in progress".
            meridian_flip_in_progress_ = false;
            meridian_flip_pending_ = false;
            state_ = MountStatus::State::TRACKING;
            track_count_++;
            
            // Meridian flip sentinel for non-equatorial mounts
            // Set time_to_meridian_ to a large positive value before the tracking
            // thread starts, so getTimeToMeridian() never returns 0 (default) for
            // ALT_AZ or CASUAL mounts where meridian flips are not applicable.
            if (config_.mount_config.mount_type != config::MountType::EQUATORIAL) {
                time_to_meridian_ = 24.0;
                pier_side_ = 1;
            }

            // Reset the once-per-session mode log flags so a changed tracking
            // mode is reflected in the next session's logs.
            pos_mode_logged_ = false;
            vel_mode_logged_ = false;
            alt_az_pos_mode_logged_ = false;
            alt_az_vel_mode_logged_ = false;

            if (config_.mount_config.mount_type == config::MountType::EQUATORIAL &&
                !usePositionTrackingMode()) {
                // ── EQUATORIAL velocity-mode tracking ──────────────────────
                // User explicitly enabled velocity mode via config flag
                // equatorial_tracking_velocity_mode.  The tracking loop will
                // periodically send updated setVelocity() calls (rate changes
                // are detected via last_sent_rate_* thresholds).
                // Reset drift-correction state for the new tracking session.
                drift_correction_initialized_ = false;
                drift_trim_axis1_ = 0.0;
                drift_trim_axis2_ = 0.0;
                last_drift_correction_time_ = std::chrono::steady_clock::time_point{};
                bool velocity_set_ok = false;
                if (hal_axis1_motor_ && hal_axis2_motor_) {
                    bool ok1 = hal_axis1_motor_->setVelocity(axis1_tracking_rate, config_.mount_config.tracking_acceleration);
                    bool ok2 = hal_axis2_motor_->setVelocity(axis2_tracking_rate, config_.mount_config.tracking_acceleration);
                    velocity_set_ok = ok1 && ok2;
                } else {
                    // No HAL motors — simulated tracking.  Velocity targets are
                    // accepted and the tracking loop advances positions internally.
                    velocity_set_ok = true;
                }
                if (!velocity_set_ok) {
                    MOUNT_LOG_ERROR("startTracking: failed to set velocity targets — aborting");
                    axis1_rate_ = 0.0;
                    axis2_rate_ = 0.0;
                    state_ = MountStatus::State::IDLE;
                    return false;
                }
                // Reset last-sent rate cache to NaN so the tracking loop
                // sends the initial velocity command on its first iteration.
                last_sent_rate_1_ = std::numeric_limits<double>::quiet_NaN();
                last_sent_rate_2_ = std::numeric_limits<double>::quiet_NaN();
            } else if (usePositionTrackingMode()) {
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                // ── EQUATORIAL position-mode tracking (default) ────────────
                // Robust position mode — we update the target position
                // periodically in the tracking loop via setPosition().
                // Initial slew to the target must use the configured slew velocity,
                // not the sidereal tracking rate. Using ~2× the sidereal servo rate
                // (≈3°/s) made "Slew & Track" move the mount imperceptibly slowly
                // toward a distant object, so the mount appeared not to move at all.
                const double TRACK_POS_VEL = config_.mount_config.max_slew_rate > 0.0
                    ? config_.mount_config.max_slew_rate
                    : std::max(axis1_tracking_rate * 2.0, 2.0);  // °/s servo
                // Residual to the live drive position captured during the
                // per-axis wrap below; used to select a gentle profile for the
                // initial position command when the mount is already near the
                // target (the post-slew auto-track case) instead of snapping at
                // max slew rate + slew acceleration.
                double initial_d1 = 0.0;  // RA residual [servo deg]
                double initial_d2 = 0.0;  // Dec residual [servo deg]
                // Validate the Dec target against the physical drive position
                // (RELATIVE check, not an absolute magnitude check).  The drive's
                // raw counter can legitimately be millions of degrees after a long
                // session or a previous runaway, so the raw target may legitimately
                // be large too — what matters is whether it is close to the drive.
                // A corrupt home offset (or an axis that has spun since the last
                // home) makes the target far from the drive; commanding it would
                // spin the axis, so reject and ask the operator to re-home.
                {
                    const double dec_gear_v = decGear();
                    const double full_turn_dec = 360.0 * dec_gear_v;
                    double ref_dec = raw_servo_axis2_position_ - home_offset_axis2_;
                    try {
                        if (hal_axis2_motor_ && hal_axis2_motor_->isEnabled()) {
                            const double act2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                            if (std::isfinite(act2)) ref_dec = act2;
                        }
                    } catch (const std::exception& e) {
                        MOUNT_LOG_DEBUG("startTracking Dec validation: {}", e.what());
                    }
                    // Dec is stationary during sidereal tracking, but the raw target
                    // (dec*gear − home_offset) can land many worm turns from the
                    // physical drive when home_offset_axis2_ is large (e.g. a drive
                    // whose "set origin" did not actually zero the counter).  Shift it
                    // by WHOLE Dec turns so the resolved telescope Dec is preserved and
                    // the drive never chases a distant absolute target — the previous
                    // reject-only check admitted targets up to a full Dec turn away,
                    // which the drive then chased at max slew rate ("Dec-axis position
                    // desync" runaway).
                    double d2 = axis2_target_ - ref_dec;
                    d2 = std::fmod(d2, full_turn_dec);
                    if (d2 > full_turn_dec / 2.0) d2 -= full_turn_dec;
                    else if (d2 < -full_turn_dec / 2.0) d2 += full_turn_dec;
                    axis2_target_ = ref_dec + d2;
                    initial_d2 = d2;
                    // After re-wrapping, a remaining offset beyond half a Dec turn
                    // means the home offset's fractional part is corrupt — reject.
                    if (std::abs(d2) > 180.0 * dec_gear_v) {
                        MOUNT_LOG_ERROR("startTracking: Dec target {:.2f}° is {:.2f}° away from "
                                        "the drive position {:.2f}° — corrupt home offset? "
                                        "Re-home the mount before tracking.",
                                        axis2_target_, d2, ref_dec);
                        axis1_rate_ = 0.0;
                        axis2_rate_ = 0.0;
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Dec-axis position desync — re-home required";
                        return false;
                    }
                }
                // RA target: periodic axis — re-wrap to the drive's multi-turn window.
                {
                    const double ha_gear_v = haGear();
                    const double full_turn_ha = 360.0 * ha_gear_v;
                    double ref_ha = raw_servo_axis1_position_ - home_offset_axis1_;
                    try {
                        if (hal_axis1_motor_ && hal_axis1_motor_->isEnabled()) {
                            const double act1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                            if (std::isfinite(act1)) ref_ha = act1;
                        }
                    } catch (const std::exception& e) {
                        MOUNT_LOG_DEBUG("startTracking RA validation: {}", e.what());
                    }
                    // P0-2 follow-up: keep the target when it already lies inside the
                    // HA soft limits.  Re-wrapping it to the nearest turn of the drive
                    // would undo the low-winding equivalent chosen above (e.g. -27.7°
                    // became +332.3° again here).
                    const double target_tel_ha =
                        (axis1_target_ + home_offset_axis1_) / ha_gear_v;
                    const bool target_in_limits =
                        target_tel_ha >= config_.safety_config.soft_limit_axis1_min - 1e-9 &&
                        target_tel_ha <= config_.safety_config.soft_limit_axis1_max + 1e-9;
                    double d1 = axis1_target_ - ref_ha;
                    if (!config_.safety_config.soft_limits_enabled || !target_in_limits) {
                        d1 = std::fmod(d1, full_turn_ha);
                        if (d1 > full_turn_ha / 2.0) d1 -= full_turn_ha;
                        else if (d1 < -full_turn_ha / 2.0) d1 += full_turn_ha;
                        axis1_target_ = ref_ha + d1;
                    }
                    initial_d1 = d1;
                }

                bool pos_ok = false;
                if (hal_axis1_motor_ && hal_axis2_motor_) {
                    // Distance-aware profile for the initial position command.
                    // When tracking is started right after a slew (the
                    // auto-bootstrap "track after slew" flow), the drive is
                    // already at/near the target; re-commanding it at max slew
                    // rate + slew acceleration produced a sharp corrective nudge
                    // on the axis that had just settled (usually RA).  Far
                    // targets keep the full slew profile so "Slew & Track" from
                    // a distant object still moves promptly.  The threshold
                    // matches the tracking loop's own close/far decision.
                    const double close1 = std::max(config_.mount_config.position_tolerance, 0.05) *
                                          std::max(haGear(), 1.0) * 4.0;
                    const double close2 = std::max(config_.mount_config.position_tolerance, 0.05) *
                                          std::max(decGear(), 1.0) * 4.0;
                    const bool far1 = std::abs(initial_d1) > close1;
                    const bool far2 = std::abs(initial_d2) > close2;
                    const double track_vel1 = std::max(std::abs(axis1_tracking_rate), 0.01);
                    const double track_vel2 = std::max(std::abs(axis2_tracking_rate), 0.01);
                    // Acceleration for the far case is also bounded and continuous:
                    // it starts at tracking_acceleration right at the close threshold
                    // and ramps up to slew_acceleration only for genuinely distant
                    // targets.  The previous far case always used slew_acceleration,
                    // which snapped a just-past-threshold residual and overshot the
                    // settled axis (usually RA).
                    // A tracking start far from the target must not use the full
                    // slew profile: commanding ~2400 dps at 10000 deg/s^2 for a
                    // 2.5 deg error tripped the drive's current-control fault
                    // (EMCY 0x2300).  Bound the corrective profile independently
                    // so a new object tracked without a prior slew is approached
                    // gently instead of faulting the axis.
                    const double catchup_factor =
                        config_.mount_config.tracking_catchup_velocity_factor > 0.0
                            ? config_.mount_config.tracking_catchup_velocity_factor : 1.0;
                    const double catchup_acc_cap =
                        config_.mount_config.tracking_catchup_acceleration > 0.0
                            ? config_.mount_config.tracking_catchup_acceleration
                            : config_.mount_config.tracking_acceleration;
                    const double catchup_vel_cap = std::min(
                        config_.mount_config.max_slew_rate,
                        std::max(config_.mount_config.max_tracking_rate,
                                 std::abs(axis1_tracking_rate)) * catchup_factor);
                    const double catchup_acc1 = std::min(
                        {config_.mount_config.slew_acceleration, catchup_acc_cap,
                         config_.mount_config.tracking_acceleration +
                             std::max(0.0, std::abs(initial_d1) - close1) * 2.0});
                    const double catchup_acc2 = std::min(
                        {config_.mount_config.slew_acceleration, catchup_acc_cap,
                         config_.mount_config.tracking_acceleration +
                             std::max(0.0, std::abs(initial_d2) - close2) * 2.0});
                    if ((far1 || far2) &&
                        std::max(std::abs(initial_d1) / std::max(haGear(), 1.0),
                                 std::abs(initial_d2) / std::max(decGear(), 1.0)) > 1.0) {
                        MOUNT_LOG_WARN("startTracking: large residual "
                                       "(axis1={:.2f}°, axis2={:.2f}° telescope); "
                                       "catch-up limited to {:.1f}°/s at {:.1f}°/s² "
                                       "(raise tracking_catchup_* or slew first)",
                                       initial_d1 / std::max(haGear(), 1.0),
                                       initial_d2 / std::max(decGear(), 1.0),
                                       catchup_vel_cap, catchup_acc_cap);
                    }
                    // Exact-stop catch-up velocity: bounded by sqrt(accel * residual)
                    // so the drive can decelerate to a full stop within the residual,
                    // and by the tracking catch-up cap above.
                    const double catchup1 = std::max(track_vel1,
                        exactStopVelocity(std::abs(initial_d1), catchup_acc1, catchup_vel_cap));
                    const double catchup2 = std::max(track_vel2,
                        exactStopVelocity(std::abs(initial_d2), catchup_acc2, catchup_vel_cap));
                    const double vel1 = far1 ? catchup1 : track_vel1;
                    const double vel2 = far2 ? catchup2 : track_vel2;
                    const double acc1 = far1 ? catchup_acc1 : config_.mount_config.tracking_acceleration;
                    const double acc2 = far2 ? catchup_acc2 : config_.mount_config.tracking_acceleration;
                    bool ok1 = hal_axis1_motor_->setPosition(axis1_target_, vel1, acc1);
                    bool ok2 = hal_axis2_motor_->setPosition(axis2_target_, vel2, acc2);
                    pos_ok = ok1 && ok2;
                } else {
                    // No HAL motors — simulated tracking.  Position targets are
                    // accepted and the tracking loop advances positions internally.
                    pos_ok = true;
                }
                if (!pos_ok) {
                    MOUNT_LOG_ERROR("startTracking: failed to set position targets — aborting");
                    axis1_rate_ = 0.0;
                    axis2_rate_ = 0.0;
                    state_ = MountStatus::State::IDLE;
                    return false;
                }
                // Anchor the position-update cadence to the current iteration
                // counter and clear the previous session's update clock.  Without
                // this, the first update of a re-target session fires immediately
                // with a stale measured interval (potentially hours), producing an
                // enormous position lead and a sudden high-speed RA slew that the
                // operator sees as uncontrolled rotation.
                last_pos_update_iter_ = tracking_iteration_count_;
                last_pos_update_time_ = std::chrono::steady_clock::time_point{};
                } else {
                    // ── ALT_AZ / CASUAL position-mode tracking ─────────────
                    // Initial slew uses the configured slew velocity; the loop
                    // then advances both targets from the position-dependent
                    // tracking rates.
                    const double TRACK_POS_VEL = config_.mount_config.max_slew_rate > 0.0
                        ? config_.mount_config.max_slew_rate
                        : 2.0;
                    bool pos_ok = false;
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        bool ok1 = hal_axis1_motor_->setPosition(axis1_target_, TRACK_POS_VEL, config_.mount_config.slew_acceleration);
                        bool ok2 = hal_axis2_motor_->setPosition(axis2_target_, TRACK_POS_VEL, config_.mount_config.slew_acceleration);
                        pos_ok = ok1 && ok2;
                    } else {
                        // No HAL motors — simulated tracking.
                        pos_ok = true;
                    }
                    if (!pos_ok) {
                        MOUNT_LOG_ERROR("startTracking: failed to set position targets — aborting");
                        axis1_rate_ = 0.0;
                        axis2_rate_ = 0.0;
                        state_ = MountStatus::State::IDLE;
                        return false;
                    }
                    last_pos_update_iter_ = tracking_iteration_count_;
                    last_pos_update_time_ = std::chrono::steady_clock::time_point{};
                }
            } else {
                // ALT_AZ / CASUAL: use velocity mode (unchanged).
                // Reset the drift-correction state so the new session's reference
                // trajectory starts from the current physical position rather than
                // stale integrated values left over from a previous session.
                drift_correction_initialized_ = false;
                drift_trim_axis1_ = 0.0;
                drift_trim_axis2_ = 0.0;
                last_drift_correction_time_ = std::chrono::steady_clock::time_point{};
                bool velocity_set_ok = false;
                if (hal_axis1_motor_ && hal_axis2_motor_) {
                    bool ok1 = hal_axis1_motor_->setVelocity(axis1_tracking_rate, config_.mount_config.tracking_acceleration);
                    bool ok2 = hal_axis2_motor_->setVelocity(axis2_tracking_rate, config_.mount_config.tracking_acceleration);
                    velocity_set_ok = ok1 && ok2;
                } else {
                    // No HAL motors — simulated tracking.  Velocity targets are
                    // accepted and the tracking loop advances positions internally.
                    velocity_set_ok = true;
                }
                if (!velocity_set_ok) {
                    MOUNT_LOG_ERROR("startTracking: failed to set velocity targets — aborting");
                    axis1_rate_ = 0.0;
                    axis2_rate_ = 0.0;
                    state_ = MountStatus::State::IDLE;
                    return false;
                }
            }
            
            // Start HAL interface — enables periodic hardware I/O for motor control,
            // encoder feedback, and safety monitoring during tracking operations.
            if (hal_interface_) {
                hal_interface_->start();
            }
            
            // Reset the delta-tracking correction state for the new tracking
            // session.  The E1 fix applies nutation/TPoint/refraction corrections
            // as deltas versus the previous iteration; carrying over the last
            // values from a previous session (a different sky position) would
            // inject a spurious position jump on the first iteration.
            last_nutation_correction_axis1_ = 0.0;
            last_nutation_correction_axis2_ = 0.0;
            last_tpoint_correction_axis1_ = 0.0;
            last_tpoint_correction_axis2_ = 0.0;
            last_refraction_correction_axis1_ = 0.0;
            last_refraction_correction_axis2_ = 0.0;
            corrections_primed_ = false;
            refraction_masked_ = false;
            accumulated_correction_axis1_ = 0.0;
            accumulated_correction_axis2_ = 0.0;
            smoothed_rate_factor_ = 1.0;
            rate_factor_primed_ = false;
            tracking_error_retry_count_ = 0;
            tracking_auto_restart_count_ = 0;
            adaptive_lead_s_ = 0.0;
            catchup_active_axis1_ = false;
            catchup_active_axis2_ = false;
            last_drive_enabled_[0] = true;
            last_drive_enabled_[1] = true;
            drive_enable_flicker_count_[0] = 0;
            drive_enable_flicker_count_[1] = 0;
            stall_check_initialized_ = false;
            last_stall_guide_ms_ = 0;
            last_stall_drive1_ = 0.0;
            last_stall_drive2_ = 0.0;
            last_stall_target1_ = 0.0;
            last_stall_target2_ = 0.0;
            last_seen_target1_ = 0.0;
            last_seen_target2_ = 0.0;
            last_stall_check_ = std::chrono::steady_clock::time_point{};
            // Reset the persistent guider offset and any active guide-pulse rate
            // for the new tracking session (a stale velocity would be applied as
            // a spurious first-iteration pulse).
            guider_pos_offset_axis1_ = 0.0;
            guider_pos_offset_axis2_ = 0.0;
            guide_rate_axis1_ = 0.0;
            guide_rate_axis2_ = 0.0;
            guide_remaining_s_axis1_ = 0.0;
            guide_remaining_s_axis2_ = 0.0;
            // Reset the HA/Dec target-jump diagnostics for the new tracking
            // session, so the first update is not compared (or clamped)
            // against a stale target from a previous object.
            prev_dec_target_log_ = 0.0;
            has_prev_dec_target_log_ = false;
            prev_ha_target_log_ = 0.0;
            has_prev_ha_target_log_ = false;
            large_residual_count_ = 0;
            last_large_residual_ = 0.0;

            // Tag the telemetry log with the new target so the CSV logger
            // rotates to a fresh file when the tracked object changes.
            setTrackingLogObject(
                makeTrackingTargetKey(tracking_target_ra_hours_, tracking_target_dec_deg_),
                makeTrackingTargetKey(tracking_target_ra_hours_, tracking_target_dec_deg_));

            tracking_active_ = true;
            // Reset the split-loop command snapshot (no stale command on start).
            {
                std::unique_lock<std::shared_mutex> clk(command_mutex_);
                tracking_command_ = TrackingCommand{};
            }
        }  // end state_mutex_ scope
        
        // Notify status callback outside state_mutex_ lock
        notifyStatusChanged();  // IDLE → TRACKING (or other → TRACKING)

        // Full "stop → slew → wait → track" sequence for object changes.  The
        // stop() and target computation already happened above; here, when the
        // computed target is far from the physical drive, slew to it at the
        // configured slew velocity and WAIT for target_reached before starting
        // the tracking loop — instead of closing the gap with the slow catch-up
        // velocity (which can take many seconds and trip the residual guard).
        if (hal_axis1_motor_ && hal_axis2_motor_) {
            double cur1 = 0.0, cur2 = 0.0;
            bool have_cur = false;
            try {
                cur1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                cur2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                have_cur = std::isfinite(cur1) && std::isfinite(cur2);
            } catch (const std::exception&) {}
            if (have_cur) {
                const double ha_gear_st = std::max(haGear(), 1.0);
                const double dec_gear_st = std::max(decGear(), 1.0);
                const double dist1_tel = std::abs(axis1_target_ - cur1) / ha_gear_st;
                const double dist2_tel = std::abs(axis2_target_ - cur2) / dec_gear_st;
                const double slew_threshold_tel =
                    std::max(config_.mount_config.position_tolerance, 0.05) * 4.0;
                if (dist1_tel > slew_threshold_tel || dist2_tel > slew_threshold_tel) {
                    MOUNT_LOG_INFO("startTracking: target is {:.2f}°/{:.2f}° (HA/Dec) away — "
                                   "slewing before tracking", dist1_tel, dist2_tel);
                    // ASYNCHRONOUS slew: command the drive and return immediately.
                    // The position-mode catch-up profile issued above already
                    // drives the mount toward the target in the background; for
                    // velocity mode this is the initial slew command.  The
                    // previous implementation waited in a loop for
                    // targetReached(), which held the calling gRPC/INDI RPC for
                    // the entire slew duration (tens of seconds) and caused
                    // INDI/ASCOM timeouts.  The tracking loop reports progress
                    // via WatchState and handles drive faults itself.
                    try {
                        hal_axis1_motor_->setPosition(axis1_target_,
                            config_.mount_config.max_slew_rate, config_.mount_config.slew_acceleration);
                        hal_axis2_motor_->setPosition(axis2_target_,
                            config_.mount_config.max_slew_rate, config_.mount_config.slew_acceleration);
                    } catch (const std::exception& e) {
                        MOUNT_LOG_WARN("startTracking: slew command failed: {}", e.what());
                    }
                }
            }
        }

        // Lock thread_mutex_ only for the work_thread_ assignment (not held during join above)
        {
            std::lock_guard<std::shared_mutex> tlock(*thread_mutex_);
            // Split loop: start the communication (command ticker) thread first so
            // it is ready to consume the first snapshot published by the calc loop.
            if (config_.tracking_config.split_tracking_loop) {
                io_active_ = true;
                // Start the reader (telemetry) first, then the writer (command
                // ticker) so both are ready when the calc loop publishes.
                io_reader_thread_ = std::thread(&Impl::trackingIoReaderLoop, this);
                io_writer_thread_ = std::thread(&Impl::trackingIoWriterLoop, this);
            }
            work_thread_ = std::thread([this, axis1_tracking_rate, axis2_tracking_rate, mode,
                                        customRateRaArcsecPerSec, customRateDecArcsecPerSec]() {
            // Track actual elapsed time between iterations, not hardcoded 0.1s.
            // When the scheduler delays wake-up (e.g. sleep_for(100ms) takes 200ms+),
            // using a hardcoded dt causes position under/over-correction.
            //
            // Loop period: in the split-loop variant the calc thread is clocked by
            // calc_update_hz (default 50 Hz) so the expensive astronomy runs at a
            // lower rate than the io ticker; the legacy single loop keeps
            // tracking_update_ms for backward compatibility
            // (docs/pl/propozycja_podzialu_watku_sledzenia.md §6).
            const auto calc_period = std::chrono::microseconds(
                config_.tracking_config.split_tracking_loop
                    ? 1000000 / std::max(1, config_.tracking_config.calc_update_hz)
                    : config_.tracking_config.tracking_update_ms * 1000);
            auto last_iteration = std::chrono::steady_clock::now();
            // ignore_errors recovery: when a controller error interrupts an
            // active tracking session, re-enter the loop after clearing the
            // drive faults so the status stays TRACKING (never IDLE). Bounded
            // by tracking_error_retries to avoid an endless retry loop when the
            // underlying condition is persistent.
            const int max_ignored_errors =
                std::max(1, config_.tracking_config.tracking_error_retries);
            int ignored_error_count = 0;
            // Declared outside the retry loop: the auto-restart policy after the
            // loop also needs the final state/message.
            MountStatus::State exit_state{};
            std::string exit_error;
            for (;;) {
            while (tracking_active_) {
                std::this_thread::sleep_for(calc_period);
                
                // Measure actual elapsed time since last iteration
                auto now = std::chrono::steady_clock::now();
                double dt = std::chrono::duration<double>(now - last_iteration).count();
                last_iteration = now;
                // Clamp the integration step while keeping the raw dt for the
                // watchdog. A scheduler stall (or suspend/resume) must not inject
                // a multi-degree position step in a single iteration.
                const double step_dt = std::min(dt, 1.0);
                
                // Flags for state transitions that happen mid-iteration inside the lock.
                // These are checked after the lock scope ends so callbacks can fire
                // without holding state_mutex_ (prevents deadlock if user callback
                // re-enters the controller via getStatus() etc.).
                // Declare variables for I/O operations outside the lock scope
                bool hal_safety_error = false;
                std::string hal_safety_error_msg;
                bool meridian_flip_triggered_ = false;
                bool flip_completed_ = false;
                double snap_rate_1 = 0, snap_rate_2 = 0;
                double snap_guide_rate_1 = 0, snap_guide_rate_2 = 0;
                double snap_guide_remaining_1 = 0, snap_guide_remaining_2 = 0;
                double snap_rate_factor = 1.0;
                double snap_tracking_accel = 0;
                double snap_temperature = 20.0;
                bool have_encoder_measurement = false;
                double enc_meas1 = 0.0, enc_meas2 = 0.0;
                bool is_tracking = false;
                double snap_target_ra = 0.0;
                double snap_target_dec = 0.0;
                double snap_flip_ha_target = 0.0;
                double snap_flip_dec_target = 0.0;
                bool snap_flip_targets_pending = false;
                
                if (config_.tracking_config.split_tracking_loop) {
                    // Split loop: the io_reader_thread_ owns safety/sensor I/O and
                    // publishes TrackingTelemetry.  Consume the snapshot here with a
                    // short shared_lock copy (no I/O performed under the lock).
                    TrackingTelemetry tel;
                    {
                        std::shared_lock<std::shared_mutex> tlk(telemetry_mutex_);
                        tel = tracking_telemetry_;
                    }
                    if (tel.valid &&
                        (tel.safety_state == static_cast<int>(hal::SafetyStatus::State::EMERGENCY_STOP) ||
                         tel.safety_state == static_cast<int>(hal::SafetyStatus::State::ERROR))) {
                        const std::string msg = tel.safety_message.empty()
                            ? std::string("ERROR") : tel.safety_message;
                        MOUNT_LOG_ERROR("HAL safety monitor triggered: state={}", msg);
                        hal_safety_error = true;
                        hal_safety_error_msg = "HAL safety monitor: " + msg;
                    }
                    if (tel.valid && std::isfinite(tel.pos1) && std::isfinite(tel.pos2)) {
                        have_encoder_measurement = true;
                        enc_meas1 = tel.pos1;
                        enc_meas2 = tel.pos2;
                    }
                } else {
                // ---- I/O Block 1 (legacy single-loop): HAL safety monitor check ----
                // Reading hardware safety status is I/O-bound and takes significant time
                // (CANopen SDO or similar). We read it here without state_mutex_ held,
                // then only take the lock briefly to set error state if needed.
                if (hal_safety_monitor_) {
                    try {
                        auto safety_status = hal_safety_monitor_->getStatus();
                        if (safety_status.overall_state == hal::SafetyStatus::State::EMERGENCY_STOP ||
                            safety_status.overall_state == hal::SafetyStatus::State::ERROR) {
                            std::string smsg = safety_status.getStateString();
                            for (int ax = 0; ax < 3; ++ax) {
                                if (!safety_status.axes_status[ax].error_message.empty()) {
                                    smsg += " | axis" + std::to_string(ax) + ": " +
                                            safety_status.axes_status[ax].error_message;
                                }
                            }
                            MOUNT_LOG_ERROR("HAL safety monitor triggered: state={}", smsg);
                            hal_safety_error = true;
                            hal_safety_error_msg = "HAL safety monitor: " + smsg;
                        }
                        hal_safety_monitor_->checkLimits(0);
                        hal_safety_monitor_->checkLimits(1);
                    } catch (const std::exception& e) {
                        MOUNT_LOG_WARN("HAL safety monitor error: {}", e.what());
                    }
                }
                
                // ---- I/O Block 2: HAL sensor reads (outside state_mutex_, under env_mutex_) ----
                // Environmental sensor reads (temperature, pressure, humidity) are I/O-bound
                // and use the dedicated env_mutex_ to avoid contention on state_mutex_.
                if (hal_sensor_interface_ && hal_sensor_interface_->isInitialized()) {
                    try {
                        auto readings = hal_sensor_interface_->readAll();
                        {
                            std::lock_guard<std::shared_mutex> env_lock(*env_mutex_);
                            for (const auto& reading : readings) {
                                if (reading.valid) {
                                    switch (reading.type) {
                                        case hal::SensorType::TEMPERATURE:
                                            env_temperature_ = reading.value;
                                            break;
                                        case hal::SensorType::PRESSURE:
                                            env_pressure_ = reading.value;
                                            break;
                                        case hal::SensorType::HUMIDITY:
                                            env_humidity_ = reading.value;
                                            break;
                                        default:
                                            // Other sensor types (current, voltage, etc.) are
                                            // not directly used by mount controller calculations
                                            break;
                                    }
                                }
                            }
                        }
                    } catch (const std::exception& e) {
                        // Non-critical: log at debug level, continue with existing values
                        MOUNT_LOG_DEBUG("HAL sensor read error: {}", e.what());
                    }
                }

                // Legacy single-loop: read the raw drive positions at a low cadence
                // for the KF measurement (split-loop uses telemetry instead).
                // Reads can block ~1 s per axis, so decimate to ~1 Hz (20 iterations
                // at the default 50 ms legacy period).
                if (++legacy_encoder_read_counter_ >= 20) {
                    legacy_encoder_read_counter_ = 0;
                    if (hal_axis1_motor_ && hal_axis2_motor_ &&
                        hal_axis1_motor_->isEnabled() && hal_axis2_motor_->isEnabled()) {
                        try {
                            const double r1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                            const double r2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                            if (std::isfinite(r1) && std::isfinite(r2)) {
                                have_encoder_measurement = true;
                                enc_meas1 = r1;
                                enc_meas2 = r2;
                            }
                        } catch (const std::exception& e) {
                            MOUNT_LOG_DEBUG("Legacy KF encoder read: {}", e.what());
                        }
                    }
                }
                }  // end legacy inline I/O (split_tracking_loop == false)
                
                {   // Inner scope for state_mutex_ lock — computation only, no I/O
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                
                // Keep the reported physical position fresh during tracking.
                // enc_meas* were snapshotted from the raw drive frame above, so
                // add the home offset to match raw_servo_axis*'s telescope frame.
                if (have_encoder_measurement) {
                    raw_servo_axis1_position_ = enc_meas1 + home_offset_axis1_;
                    raw_servo_axis2_position_ = enc_meas2 + home_offset_axis2_;
                }

                if (!tracking_active_) break;
                if (state_ != MountStatus::State::TRACKING &&
                    state_ != MountStatus::State::MERIDIAN_FLIP) break;

                // Persistent Dec-axis desync: the drive position diverged from the
                // fixed Dec target beyond the safety window for many consecutive
                // updates.  Stop tracking and enter ERROR so the Dec axis does not
                // keep spinning (and flooding the bus) — the operator can then re-home.
                if (dec_desync_count_ > 30) {
                    dec_desync_count_ = 0;
                    MOUNT_LOG_ERROR("Dec-axis position desync persisted — stopping tracking. "
                                    "Please re-home the mount (Sync/Home) before tracking again.");
                    state_ = MountStatus::State::ERROR;
                    error_message_ = "Dec-axis position desync — re-home required";
                    break;
                }
                
                // Track iteration count and timing for metrics
                tracking_iteration_count_++;
                total_update_time_ms_ += dt * 1000.0;

                // Periodic telescope position logging (every 100 iterations ≈ 10 s).
                // Reports the actual telescope axis position (in mount degrees) alongside
                // the tracking rates, so the operator can verify the mount is tracking correctly.
                if (tracking_iteration_count_ % 100 == 0) {
                    MOUNT_LOG_INFO("Tracking pos: axis1={:.4f}° axis2={:.4f}° "
                                   "| rate: axis1={:.6f}°/s axis2={:.6f}°/s "
                                   "| iter={} dt={:.3f}s",
                                   axis1_position_, axis2_position_,
                                   axis1_rate_, axis2_rate_,
                                   tracking_iteration_count_, dt);
                }

                // Apply soft safety limits: evaluate zones and get rate scaling factor
                if (flip_soft_limit_cooldown_ > 0) flip_soft_limit_cooldown_--;
                double rate_factor = evaluateSoftLimits(axis1_position_, axis2_position_);
                
                // Guard against NaN rate_factor (from non-finite positions passed to evaluateSoftLimits
                // or internal numerical error). A NaN rate_factor would propagate through rates to
                // positions, silently corrupting all subsequent calculations.
                if (!std::isfinite(rate_factor)) {
                    MOUNT_LOG_ERROR("Non-finite rate factor from evaluateSoftLimits: rate_factor={}, "
                             "axis1={}, axis2={}", rate_factor, axis1_position_, axis2_position_);
                    state_ = MountStatus::State::ERROR;
                    error_message_ = "Numerical error: NaN/Inf rate factor from soft limit evaluation";
                    break;
                }

                // Smooth the soft-limit deceleration factor so crossing a zone
                // boundary does not produce a step change in commanded velocity.
                // The hard-limit ERROR path (checked separately on
                // soft_limit_distance_* < 0) is unaffected by this smoothing.
                if (!rate_factor_primed_) {
                    smoothed_rate_factor_ = rate_factor;
                    rate_factor_primed_ = true;
                } else {
                    constexpr double RATE_FACTOR_SMOOTHING_ALPHA = 0.3;
                    smoothed_rate_factor_ += RATE_FACTOR_SMOOTHING_ALPHA *
                        (rate_factor - smoothed_rate_factor_);
                }
                rate_factor = smoothed_rate_factor_;
                
                // Watchdog: detect tracking loop thread freeze.
                // If sleep_for(100ms) doesn't return (scheduler hang, I/O deadlock, kernel
                // freeze) or the total iteration time exceeds the watchdog threshold, the
                // mount would silently lose tracking. This guard catches that by checking
                // the actual elapsed dt against a 5-second timeout threshold.
                if (dt > 5.0) {
                    MOUNT_LOG_ERROR("Tracking loop watchdog timeout: iteration took {:.3f}s "
                             "(expected ~0.1s). axis1={}, axis2={}",
                             dt, axis1_position_, axis2_position_);
                    state_ = MountStatus::State::ERROR;
                    error_message_ = "Tracking loop watchdog timeout: iteration took " +
                                     std::to_string(dt) + "s";
                    break;
                }
                
                // Read base tracking rates and guider position offsets under rate_mutex_.
                // Guider deltas are accumulated in applyGuiderCorrection() as a position
                // offset (degrees) and applied directly to axis positions — independent
                // of the loop frequency (dt). Each correction is consumed exactly once
                // (reset to zero) to prevent unbounded accumulation.
                double current_rate_1, current_rate_2;
                {
                	std::shared_lock<std::shared_mutex> rate_lock(*rate_mutex_);
                	current_rate_1 = axis1_rate_;
                	current_rate_2 = axis2_rate_;
                	snap_guide_rate_1 = guide_rate_axis1_;
                	snap_guide_rate_2 = guide_rate_axis2_;
                	snap_guide_remaining_1 = guide_remaining_s_axis1_;
                	snap_guide_remaining_2 = guide_remaining_s_axis2_;
                }
                
                // Scale tracking rates in the deceleration zone. Axis1 is always
                // limited by the per-mount policy; axis2 is limited only when it is
                // not the periodic azimuth-like axis, so it must keep full rate.
                const SoftLimitPolicy rate_policy =
                    softLimitPolicyFor(config_.mount_config.mount_type,
                                       config_.mount_config.axis_convention);
                const double rate_factor_axis2 = rate_policy.limit_axis2 ? rate_factor : 1.0;
                current_rate_1 *= rate_factor;
                current_rate_2 *= rate_factor_axis2;
                
                // Update positions: rate-based kinematic advance, plus the active
                // guide-pulse velocity so the correction is executed at the guide
                // rate (0.5x sidereal) instead of the slow tracking profile.  The
                // same displacement is folded into the persistent guider offset so
                // the recomputed absolute target stays shifted (correction
                // persists) and into the Kalman filter as a control input below.
                const double guide_step_1 =
                    (snap_guide_remaining_1 > 0.0 && std::abs(snap_guide_rate_1) > 1e-12)
                        ? snap_guide_rate_1 * step_dt : 0.0;
                const double guide_step_2 =
                    (snap_guide_remaining_2 > 0.0 && std::abs(snap_guide_rate_2) > 1e-12)
                        ? snap_guide_rate_2 * step_dt : 0.0;
                axis1_position_ += current_rate_1 * step_dt + guide_step_1;
                axis2_position_ += current_rate_2 * step_dt + guide_step_2;
                guider_pos_offset_axis1_ += guide_step_1;
                guider_pos_offset_axis2_ += guide_step_2;
                // Cap the accumulated guide offset.  A runaway guide loop
                // (e.g. PHD2 stuck retrying a calibration step) must not push
                // the absolute target tens of degrees away from the drive:
                // that leaves the mount in a permanent catch-up state (drive
                // far behind the target, star drifting at the catch-up rate)
                // and breaks subsequent calibration/guide pulses.
                constexpr double kMaxGuideOffsetArcsec = 600.0;  // 10 arcminutes (PHD2 calibration needs more than 2')
                const double max_off1 = kMaxGuideOffsetArcsec / 3600.0 * haGear();
                const double max_off2 = kMaxGuideOffsetArcsec / 3600.0 * decGear();
                guider_pos_offset_axis1_ =
                    std::clamp(guider_pos_offset_axis1_, -max_off1, max_off1);
                guider_pos_offset_axis2_ =
                    std::clamp(guider_pos_offset_axis2_, -max_off2, max_off2);
                // Consume the guide-pulse duration.  When it expires, clear the
                // velocity so the axis returns to its normal tracking profile.
                if (std::abs(snap_guide_rate_1) > 1e-12) {
                    std::unique_lock<std::shared_mutex> rate_lock(*rate_mutex_);
                    if (guide_rate_axis1_ == snap_guide_rate_1) {
                        guide_remaining_s_axis1_ -= step_dt;
                        if (guide_remaining_s_axis1_ <= 0.0) {
                            guide_rate_axis1_ = 0.0;
                            guide_remaining_s_axis1_ = 0.0;
                        }
                    }
                }
                if (std::abs(snap_guide_rate_2) > 1e-12) {
                    std::unique_lock<std::shared_mutex> rate_lock(*rate_mutex_);
                    if (guide_rate_axis2_ == snap_guide_rate_2) {
                        guide_remaining_s_axis2_ -= step_dt;
                        if (guide_remaining_s_axis2_ <= 0.0) {
                            guide_rate_axis2_ = 0.0;
                            guide_remaining_s_axis2_ = 0.0;
                        }
                    }
                }
                
                // Update raw (absolute) servo positions to keep telescope-position
                // calculations accurate ONLY for the simulated path (no hardware
                // motors).  With real HAL motors, refreshPositionsFromHAL() is the
                // single authoritative writer of raw_servo_axis*; overwriting it
                // here as well makes getStatus() alternate between the internal
                // estimate and the physical drive position — the "current position
                // jumps between several values" symptom seen in INDI.
                if (!hal_axis1_motor_ && !hal_axis2_motor_) {
                    raw_servo_axis1_position_ = axis1_position_;
                    raw_servo_axis2_position_ = axis2_position_;
                }
                
                // IMPORTANT: Do NOT normalize axis1_position to [-180, 180] here.
                // CANopen drives use absolute positioning — if the servo is at
                // position 5400° (after 1 hour of tracking at 1.5°/s servo rate),
                // normalizing to [-180, 180] would destroy the absolute reference,
                // causing the drive to spin backwards 15+ revolutions on the next
                // position target command.
                //
                // Double-precision float (53-bit mantissa) handles ~10 hours of
                // tracking at 1.5°/s servo rate (54000°) with ~10 significant
                // fractional digits remaining — far below any physically meaningful
                // position error. No periodic normalization is needed.
                
                // Guard against NaN/Inf propagation from the position update.
                // If current_rate_1 or current_rate_2 is non-finite (e.g., from guider
                // delta corruption, rate_factor=NaN caught above, or dt overflow),
                // axis positions silently become NaN without this check.
                if (!std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
                    MOUNT_LOG_ERROR("Non-finite position after rate update: "
                             "axis1={}, axis2={}, rate1={}, rate2={}, dt={}",
                             axis1_position_, axis2_position_, current_rate_1, current_rate_2, dt);
                    state_ = MountStatus::State::ERROR;
                    error_message_ = "Numerical error: NaN/Inf in axis position after rate update";
                    break;
                }
                
                // Apply Kalman filter smoothing to axis positions.
                // First inject the computed tracking rates into the KF state so the
                // prediction step uses the correct astronomical velocity (instead of
                // the KF's own lagging rate estimates from position changes alone).
                // Then predict forward using kinematic model (pos += rate * dt),
                // and finally update with measured position for optimal state estimation.
                //
                // DESIGN NOTE (deliberate — do not "fix" blindly):
                // The measurement fed to update() is the position AFTER the kinematic
                // advance above (axis1_position_ already includes rate*dt + guider).
                // The KF's own predict() also advances by rate*dt, so the innovation is
                // ~0 and the KF acts as a near-passthrough smoother — there is NO
                // double-counting of the rate in the output (the final position contains
                // exactly one rate*dt). Feeding a raw pre-advance measurement instead
                // would make the strong measurement cancel the predict() advance and
                // stall the mount, unless the KF is retuned to trust the injected rate
                // (larger R relative to Q). A proper future improvement would read the
                // raw encoder position each iteration and make the KF the authoritative
                // integrator with appropriate noise tuning.  That is deliberately NOT
                // done today: per-iteration raw reads go through readActualAxisPositions()
                // and a blocked CANopen SDO exchange can stall for ~1 s per axis, which
                // would freeze the calc loop and the gRPC/INDI interface.
                if (position_kf_ && position_kf_->initialized) {
                    // Use the tracking rates computed above (astronomical for EQUATORIAL,
                    // position-dependent for ALT-AZ/CASUAL) as the KF's velocity estimate.
                    // Without this, the KF predict() would use its own internally-derived
                    // rates (from Kalman gain * position residual), which lag behind
                    // the actual tracking rates and degrade prediction accuracy.
                    position_kf_->setRates(current_rate_1, current_rate_2);
                    position_kf_->predict(step_dt);
                    // Guider corrections enter the filter as a deterministic control
                    // input, so they are applied in full as commanded motion instead
                    // of being attenuated by the Kalman gain as if they were noise.
                    position_kf_->applyControlInput(guide_step_1, guide_step_2);
                    if (have_encoder_measurement) {
                        // Use the io-thread encoder telemetry as the authoritative
                        // measurement.  home_offset_* is added so the measurement
                        // shares axis*_position_'s frame (drive + home offset).
                        const double meas1 = enc_meas1 + home_offset_axis1_;
                        const double meas2 = enc_meas2 + home_offset_axis2_;
                        position_kf_->update(meas1, meas2);
                    } else {
                        // axis1_position_ now includes rate*dt + guide_step, which is
                        // consistent with the injected control input above
                        // (innovation ~0 and the correction survives in the output).
                        position_kf_->update(axis1_position_, axis2_position_);
                    }
                    axis1_position_ = position_kf_->pos1();
                    axis2_position_ = position_kf_->pos2();
                } else {
                    // Kalman filter unavailable — the guide-pulse displacement
                    // was already added to the integrated position above.
                }
                
                // Guard against NaN/Inf propagation from Kalman filter.
                // If the KF produces non-finite output (e.g., matrix ill-conditioning,
                // measurement with NaN, or numerical divergence), fail fast rather than
                // silently corrupting positions for all subsequent calculations.
                if (position_kf_ && position_kf_->initialized) {
                    if (!std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
                        MOUNT_LOG_ERROR("Kalman filter produced non-finite position: "
                                 "axis1={}, axis2={}", axis1_position_, axis2_position_);
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Numerical error: NaN/Inf in axis position after Kalman filter";
                        break;
                    }
                }
                
                // For Alt-Az mounts (and CASUAL in the alt-az-like convention),
                // normalize to valid angular ranges.  axis1_position_ is in servo
                // degrees; convert to telescope degrees for clamping, then back.
                //
                // CASUAL with EQUATORIAL_LIKE is deliberately SKIPPED: axis1 is
                // hour-angle-like (periodic) and axis2 is declination-like, both of
                // which are valid for any multi-turn absolute value.  Clamping HA
                // to an altitude window corrupts tracking, and folding Dec without a
                // matching 180° HA shift would flip the mount-frame direction.
                if (config_.mount_config.mount_type == config::MountType::ALT_AZ ||
                    (config_.mount_config.mount_type == config::MountType::CASUAL &&
                     config_.mount_config.axis_convention != config::AxisConvention::EQUATORIAL_LIKE)) {
                    const double alt_gear = haGear();
                    const double az_gear = decGear();
                    
                    // Convert servo degrees → telescope degrees for clamping
                    double telescope_alt = axis1_position_ / alt_gear;
                    
                    // Clamp altitude-like axis to [-5, 90] telescope degrees
                    if (telescope_alt > 90.0) telescope_alt = 90.0;
                    if (telescope_alt < -5.0) telescope_alt = -5.0;
                    
                    // Keep the azimuth-like axis continuous (multi-turn) in the
                    // internal state.  Folding it to [0, 360) every iteration
                    // creates a discontinuity at the 0/360 wrap that can perturb
                    // rate/derivative computations; getStatus() folds it for
                    // display instead.
                    axis1_position_ = telescope_alt * alt_gear;
                    // axis2_position_ is left untouched — it accumulates continuously.
                }
                
                // Check for hard limit violation (beyond limits → ERROR)
                // For Alt-Az and CASUAL mounts, axis2 is azimuth-like [0, 360) — it wraps rather
                // than hitting a hard stop, so only axis1 is checked against limits.
                // Skip soft limit checks during meridian flip — the flip
                // targets were already validated before the flip started,
                // and positions can temporarily appear out of bounds as
                // the drive slews between pier sides.
                if (config_.safety_config.soft_limits_enabled && !meridian_flip_in_progress_ && flip_soft_limit_cooldown_ <= 0) {
                    const SoftLimitPolicy sl_policy =
                        softLimitPolicyFor(config_.mount_config.mount_type,
                                           config_.mount_config.axis_convention);
                    bool limit_violation = (soft_limit_distance_axis1_ < 0.0) ||
                        (sl_policy.limit_axis2 && soft_limit_distance_axis2_ < 0.0);
                    if (limit_violation) {
                        // Log the TELESCOPE (unwrapped, home-referenced) coordinate next to
                        // the raw servo angle: the servo value alone hides how far the axis
                        // has wound against its soft/cable limit.  Observed incident: 20.9 h
                        // of uninterrupted tracking left axis1 at 129600.4° servo =
                        // +360.001° telescope (+360° is the configured winding limit) while
                        // the folded display showed HA ≈ 0.001°, i.e. "at the meridian".
                        const double tel_axis1 = axis1_position_ / haGear();
                        const double tel_axis2 = sl_policy.fold_axis2
                            ? foldDecLike(axis2_position_ / decGear())
                            : axis2_position_ / decGear();
                        MOUNT_LOG_ERROR("Tracking reached soft limit: axis1={:.1f}° (telescope {:.3f}°, "
                                        "limits [{:.1f}, {:.1f}]°), axis2={:.1f}° (telescope {:.3f}°, "
                                        "limits [{:.1f}, {:.1f}]°)",
                                        axis1_position_, tel_axis1,
                                        config_.safety_config.soft_limit_axis1_min,
                                        config_.safety_config.soft_limit_axis1_max,
                                        axis2_position_, tel_axis2,
                                        config_.safety_config.soft_limit_axis2_min,
                                        config_.safety_config.soft_limit_axis2_max);
                        state_ = MountStatus::State::ERROR;
                        // The "Soft limit reached" prefix is matched by the ignore_errors
                        // retry guard below and by operator tooling — keep it stable; the
                        // suffix tells the operator what has to happen next.
                        error_message_ = "Soft limit reached during tracking "
                                         "(axis winding limit — flip, re-home or slew away "
                                         "from the limit before resuming)";
                        break;
                    }
                }
                
                // Skip soft limit deceleration/warning logs during meridian flip.
                // The evaluateSoftLimits() call above may produce false positives as
                // the telescope position briefly appears out of bounds during the flip slew.
                if (config_.safety_config.soft_limits_enabled && soft_limit_deceleration_active_ && !meridian_flip_in_progress_) {
                    // Throttle to 1 Hz: the calc loop runs at 50 Hz and the previous
                    // unthrottled WARN produced ~50 lines/s (49 242 lines in a single
                    // deceleration event).
                    const auto now_decel = std::chrono::steady_clock::now();
                    if (last_decel_warn_ == std::chrono::steady_clock::time_point{} ||
                        std::chrono::duration<double>(now_decel - last_decel_warn_).count() >= 1.0) {
                        last_decel_warn_ = now_decel;
                        MOUNT_LOG_WARN("Soft limit deceleration active: {}", soft_limit_warning_message_);
                    }
                } else if (config_.safety_config.soft_limits_enabled && soft_limit_warning_active_) {
                    MOUNT_LOG_DEBUG("Soft limit warning: {}", soft_limit_warning_message_);
                }

                // Winding-budget monitor.  axis1_position_ (servo) ÷ gear is the
                // unwrapped, home-referenced HA coordinate that the ±soft_limit_axis1
                // stop actually protects.  Warn hours before the stop so a flip /
                // unwind can be planned instead of discovering the limit through the
                // 5° deceleration zone (observed 2026-12-13: 20.9 h of tracking ended
                // in ERROR with no actionable notice).
                if (config_.safety_config.soft_limits_enabled && !meridian_flip_in_progress_ &&
                    config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    const double ha_gear_w = haGear();
                    if (ha_gear_w > 0.0 && std::isfinite(axis1_position_)) {
                        const double winding = axis1_position_ / ha_gear_w;
                        const double margin = std::min(
                            config_.safety_config.soft_limit_axis1_max - winding,
                            winding - config_.safety_config.soft_limit_axis1_min);
                        if (margin < kWindingWarningMarginDegrees) {
                            const auto now_warn = std::chrono::steady_clock::now();
                            const bool due =
                                (last_winding_warning_ == std::chrono::steady_clock::time_point{}) ||
                                (std::chrono::duration<double>(now_warn - last_winding_warning_).count() >=
                                 kWindingWarningIntervalSeconds);
                            if (due) {
                                last_winding_warning_ = now_warn;
                                MOUNT_LOG_WARN("HA winding at {:.1f}° of the [{:.1f}, {:.1f}]° budget "
                                               "({:.1f}° left): a meridian flip is required — tracking and "
                                               "astrophotography have to pause for the flip before the axis "
                                               "reaches the stop",
                                               winding,
                                               config_.safety_config.soft_limit_axis1_min,
                                               config_.safety_config.soft_limit_axis1_max,
                                               margin);
                            }
                        }
                    }
                }
                
                // Apply astronomical corrections for equatorial tracking
                // Nutation changes the apparent position of the target by up to ~17"
                // For CASUAL and ALT_AZ mounts, position corrections use a different
                // approach (rate-based, see below), so skip EQUATORIAL-specific corrections.
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    if (!applyEquatorialCorrections(snap_temperature)) {
                        // Numerical correction failure (NaN/Inf).  If the session still
                        // has retries left, re-prime the correction state and retry the
                        // iteration instead of terminating on a single transient glitch.
                        // Safety errors (soft limit / HAL safety) are handled elsewhere
                        // and are never retried here.
                        if (config_.tracking_config.tracking_error_retries > 0 &&
                            tracking_error_retry_count_ < config_.tracking_config.tracking_error_retries) {
                            ++tracking_error_retry_count_;
                            MOUNT_LOG_WARN("Tracking correction glitch - re-priming and retrying ({}/{})",
                                           tracking_error_retry_count_,
                                           config_.tracking_config.tracking_error_retries);
                            corrections_primed_ = false;
                            last_nutation_correction_axis1_ = 0.0;
                            last_nutation_correction_axis2_ = 0.0;
                            last_tpoint_correction_axis1_ = 0.0;
                            last_tpoint_correction_axis2_ = 0.0;
                            last_refraction_correction_axis1_ = 0.0;
                            last_refraction_correction_axis2_ = 0.0;
                            accumulated_correction_axis1_ = 0.0;
                            accumulated_correction_axis2_ = 0.0;
                            state_ = MountStatus::State::TRACKING;
                            error_message_.clear();
                            continue;
                        }
                        break;
                    }
                }
                // --- ALT-AZ and CASUAL astronomical corrections ---
                // Apply nutation, TPoint, and atmospheric refraction corrections as
                // mount position offsets before computing position-dependent rates.
                // These corrections were previously only applied for EQUATORIAL mounts,
                // but they affect the apparent position of celestial objects regardless
                // of mount type.
                //
                // For ALT-AZ mounts: convert alt/az → equatorial, apply corrections,
                //   convert back to alt/az with refraction, apply position offset.
                // For CASUAL mounts: same approach via mountOrientationToEquatorial
                //   and equatorialToMountOrientation (quaternion transformations).
                else if (config_.mount_config.mount_type == config::MountType::ALT_AZ ||
                         config_.mount_config.mount_type == config::MountType::CASUAL) {
                    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                    double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
                    
                    // Convert current mount position to equatorial (mean RA/Dec)
                    double current_ra = 0.0, current_dec = 0.0;
                    bool convert_ok = false;
                    
                    // Unified rotation-based kinematics (docs/pl/analiza_typow_montazu.md):
                    // ALT_AZ and CASUAL differ only by the ENU→mount rotation Q
                    // (identity for ALT_AZ, the configured quaternion for CASUAL).
                    // Convert servo degrees → telescope mount-frame angles first.
                    const std::array<double, 4> q_corr =
                        (config_.mount_config.mount_type == config::MountType::ALT_AZ)
                            ? std::array<double, 4>{0.0, 0.0, 0.0, 1.0}
                            : mount_orientation_.quaternion;
                    double mount_alt_tel = axis1_position_ / haGear();
                    double mount_az_tel  = axis2_position_ / decGear();
                    auto eq = astro_calc_->mountOrientationToEquatorial(
                        mount_alt_tel, mount_az_tel, jd, q_corr,
                        config_.mount_config.axis_convention);
                    current_ra = eq.first;
                    current_dec = eq.second;
                    convert_ok = std::isfinite(current_ra) && std::isfinite(current_dec);
                    
                    if (convert_ok) {
                        // --- Step 1: Nutation is already folded into the transforms ---
                        // mountOrientationToEquatorial() and
                        // equatorialToMountOrientation() both derive sidereal time from
                        // core::calculateGAST() (IAU 2006/2000A apparent sidereal
                        // time), so the RA/Dec produced here is already true-of-date
                        // (apparent).  Applying
                        // applyNutation() again (which maps mean → apparent) would
                        // double-count nutation (~17") and inject a constant pointing
                        // offset on every iteration.
                        
                        // --- Step 2: Apply TPOINT corrections (in HA/Dec frame) ---
                        // TPoint models mount geometry errors in equatorial frame.
                        // Even for ALT-AZ and CASUAL mounts, the target's equatorial
                        // position needs TPoint corrections before converting back
                        // to mount coordinates.
                        if (tpoint_calibrated_) {
                            double ha_hours = lst - current_ra;
                            while (ha_hours > 12.0) ha_hours -= 24.0;
                            while (ha_hours < -12.0) ha_hours += 24.0;
                            
                            auto [corrected_ra, corrected_dec] = tpoint_model_->applyCorrections(
                                current_ra, current_dec, ha_hours, current_dec,
                                snap_temperature);
                            
                            double tp_ra_corr = corrected_ra - current_ra;
                            if (tp_ra_corr > 12.0) tp_ra_corr -= 24.0;
                            if (tp_ra_corr < -12.0) tp_ra_corr += 24.0;
                            current_ra += tp_ra_corr;
                            current_dec = corrected_dec;
                        }
                        
                        // --- Step 3: Convert back to mount position with atmospheric refraction ---
                        // Refraction lifts celestial objects, making them appear higher.
                        // This correction applies regardless of mount type.
                        {
                            double new_alt = 0.0, new_az = 0.0;
                            bool convert_back_ok = false;
                            
                            if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
                                // Convert corrected equatorial back to alt/az
                                // with refraction if enabled
                                auto ha = astro_calc_->equatorialToHorizontal(
                                    current_ra, current_dec, jd,
                                    config_.safety_config.enable_refraction_correction);
                                new_alt = ha.first;
                                new_az = ha.second;
                                convert_back_ok = std::isfinite(new_alt) && std::isfinite(new_az);
                            } else {  // CASUAL
                                // Convert through mount orientation quaternion.
                                // equatorialToMountOrientation() applies atmospheric refraction
                                // internally (apparent horizontal frame), matching the bootstrap
                                // calibration fit in runBootstrapCalibration().
                                auto mf = astro_calc_->equatorialToMountOrientation(
                                    current_ra, current_dec, jd,
                                    mount_orientation_.quaternion,
                                    config_.mount_config.axis_convention);
                                new_alt = mf.first;
                                new_az = mf.second;
                                convert_back_ok = std::isfinite(new_alt) && std::isfinite(new_az);
                                
                                // The inverse mountOrientationToEquatorial() (used earlier in this
                                // loop to derive current_ra/dec) removes refraction symmetrically,
                                // so no manual refraction compensation is needed here.
                            }
                            
                            if (convert_back_ok) {
                                // Apply as position offsets with clamping to prevent wild jumps.
                                // new_alt/new_az are in telescope degrees; axis positions are in
                                // servo degrees. Convert to a common unit (telescope) for comparison.
                                const double ha_gear_off = haGear();
                                const double dec_gear_off = decGear();
                                double current_alt_telescope = axis1_position_ / ha_gear_off;
                                double current_az_telescope  = axis2_position_ / dec_gear_off;
                                double alt_offset_telescope = new_alt - current_alt_telescope;
                                double az_offset_telescope  = new_az - current_az_telescope;

                                // For EQUATORIAL_LIKE CASUAL, axis1 is hour-angle-like and
                                // periodic, while axis2 is declination-like and may sit on the
                                // opposite pier side (|Dec-like| > 90°).  Folding the Dec-like
                                // axis alone flips the pointing direction unless the HA-like
                                // axis is shifted by 180° as well; without that coupling the
                                // offset stays ~180° and the ±1° clamp turns it into a constant
                                // per-iteration drift (the "object escaping" symptom).
                                if (config_.mount_config.mount_type == config::MountType::CASUAL &&
                                    config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                                    double raw_az_360 = std::fmod(current_az_telescope, 360.0);
                                    if (raw_az_360 < 0.0) raw_az_360 += 360.0;
                                    const double folded_az = foldDecLike(current_az_telescope);
                                    // When the fold crossed the ±90° boundary, the equivalent
                                    // pointing is on the opposite pier side: HA-like + 180°.
                                    const bool dec_on_other_pier =
                                        (raw_az_360 > 90.0 && raw_az_360 < 270.0);
                                    const double current_ha_folded =
                                        current_alt_telescope + (dec_on_other_pier ? 180.0 : 0.0);
                                    double ha_delta = new_alt - current_ha_folded;
                                    while (ha_delta > 180.0) ha_delta -= 360.0;
                                    while (ha_delta < -180.0) ha_delta += 360.0;
                                    alt_offset_telescope = ha_delta;
                                    az_offset_telescope = new_az - folded_az;
                                }
                                
                                // Clamp corrections in telescope degrees:
                                // nutation is at most ~17", refraction at most ~0.5° at low altitude
                                const double MAX_ALT_CORR = 1.0;   // degrees telescope
                                const double MAX_AZ_CORR = 2.0;    // degrees telescope
                                if (std::abs(alt_offset_telescope) > MAX_ALT_CORR) {
                                    alt_offset_telescope = std::copysign(MAX_ALT_CORR, alt_offset_telescope);
                                }
                                if (std::abs(az_offset_telescope) > MAX_AZ_CORR) {
                                    az_offset_telescope = std::copysign(MAX_AZ_CORR, az_offset_telescope);
                                }
                                
                                // Convert back to servo degrees for application
                                axis1_position_ += alt_offset_telescope * ha_gear_off;
                                axis2_position_ += az_offset_telescope * dec_gear_off;
                                
                                // IMPORTANT: Do NOT normalize axis2_position_ to [0, 360) here.
                                // CANopen drives use absolute positioning — if the servo is at
                                // position 5000° (after hours of tracking), normalizing to
                                // [0, 360) would destroy the absolute reference, causing the
                                // drive to spin backwards many revolutions on the next
                                // position target command. The sin/cos functions used in rate
                                // calculations are naturally periodic, so no normalization
                                // is needed for mathematical correctness.
                                // See §6 in docs/pl/raport_poprawek_koordynat.md.
                                
                                // Guard against NaN propagation
                                if (!std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
                                    MOUNT_LOG_ERROR("{} astronomical corrections produced non-finite position: "
                                             "axis1={}, axis2={}",
                                             (config_.mount_config.mount_type == config::MountType::ALT_AZ ? "ALT-AZ" : "CASUAL"),
                                             axis1_position_, axis2_position_);
                                    state_ = MountStatus::State::ERROR;
                                    error_message_ = "Numerical error: NaN/Inf after non-equatorial astronomical corrections";
                                    break;
                                }
                            }
                        }
                    }
                }
                
                // --- ALT-AZ / CASUAL position-dependent rate computation ---
                // Unified rotation-based kinematics (docs/pl/analiza_typow_montazu.md):
                // ALT_AZ and CASUAL are the same computation modulo the ENU→mount
                // rotation Q — identity for ALT_AZ (its axes ARE alt/az), the
                // configured orientation quaternion for CASUAL.
                if (config_.mount_config.mount_type == config::MountType::ALT_AZ ||
                    config_.mount_config.mount_type == config::MountType::CASUAL) {
                    if (!computeMountFrameRates(mode, customRateRaArcsecPerSec,
                                                customRateDecArcsecPerSec,
                                                current_rate_1, current_rate_2)) {
                        break;
                    }
                }
                
                // Publish time-to-meridian and pier side even when automatic flips
                // are disabled: the operator (Web UI, INDI, API clients) still needs
                // to know when the meridian is crossed and on which pier side the
                // telescope sits.  Previously both fields froze at their startup
                // values whenever meridian_flip_enabled was false.
                //
                // Only when the flip logic is DISABLED: with flips enabled the
                // pier-side state machine below owns pier_side_ (a completed flip
                // must keep reporting the west pier until the mount returns east).
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL &&
                    !config_.safety_config.meridian_flip_enabled) {
                    const double ha_gear_tm = haGear();
                    if (ha_gear_tm > 0.0) {
                        double ha_tm = axis1_position_ / ha_gear_tm;
                        ha_tm = std::fmod(ha_tm, 360.0);
                        if (ha_tm > 180.0) ha_tm -= 360.0;
                        else if (ha_tm < -180.0) ha_tm += 360.0;
                        time_to_meridian_ = -ha_tm / 15.0;
                        if (!meridian_flip_in_progress_) {
                            pier_side_ = (ha_tm > 0.0) ? -1 : 1;
                        }
                    }
                }

                // Meridian flip detection and execution (equatorial mounts only)
                if (config_.mount_config.mount_type != config::MountType::EQUATORIAL) {
                    // Non-equatorial mounts (ALT_AZ, CASUAL): meridian flip not applicable.
                    time_to_meridian_ = 24.0;
                    pier_side_ = 1;
                } else if (config_.safety_config.meridian_flip_enabled) {
                    // axis1_position_ is in servo degrees; convert to telescope HA degrees.
                    const double ha_gear_mf = haGear();
                    double ha = axis1_position_ / ha_gear_mf; // Telescope HA in degrees (multi-turn)
                    // Fold HA to the canonical [-180°, +180°] meridian window.
                    // axis1_position_ accumulates unbounded multi-turn servo degrees
                    // (and includes the home offset), so the raw telescope value is
                    // e.g. 356.9° when the mount is actually 3.1° EAST of the
                    // meridian.  Comparing that raw value directly against the
                    // ±hysteresis zone made the flip logic read it as "west of the
                    // meridian" and trigger a spurious meridian flip — the observed
                    // "mount suddenly slews away from the object by several to a
                    // dozen degrees" incident.
                    ha = std::fmod(ha, 360.0);
                    if (ha > 180.0) ha -= 360.0;
                    else if (ha < -180.0) ha += 360.0;

                    // Calculate time to meridian (positive = before, negative = past)
                    time_to_meridian_ = -ha / 15.0;
                    
                    // Update pier side based on HA
                    // East pier (1): HA < 0 (east of meridian, normal tracking)
                    // West pier (-1): HA > 0 (west of meridian, after flip)
                    // In the small hysteresis zone around meridian, keep the current side
                    if (ha < -config_.safety_config.meridian_flip_hysteresis_degrees && !meridian_flipped_) {
                        pier_side_ = 1;
                        // Mount has returned to the east side naturally; allow future flips
                        meridian_flipped_ = false;
                    } else if (ha > config_.safety_config.meridian_flip_hysteresis_degrees && !meridian_flip_in_progress_) {
                        pier_side_ = -1;
                    }
                    
                    // Only process flip logic when in TRACKING state (not already flipping)
                    if (state_ == MountStatus::State::TRACKING) {
                        // Winding-based trigger.  winding_axis1 is the UNWRAPPED,
                        // home-referenced HA coordinate (the actual accumulated
                        // rotation of axis1, exactly what the soft limit protects).
                        // Once it exceeds the configured acceptable winding the flip
                        // is requested regardless of the folded HA sign and regardless
                        // of meridian_flipped_ (that flag only gates the one-shot
                        // meridian-crossing trigger below).  This keeps the axis
                        // oscillating inside the winding budget instead of winding
                        // into the soft-limit stop after a long tracking session.
                        const double winding_axis1 = axis1_position_ / ha_gear_mf;
                        const double max_winding_axis1 =
                            (config_.safety_config.max_winding_axis1_degrees > 0.0)
                                ? config_.safety_config.max_winding_axis1_degrees
                                : 180.0;
                        const bool winding_exceeded =
                            std::abs(winding_axis1) >= max_winding_axis1;

                        // Meridian-crossing trigger: HA crossed from east (negative)
                        // to west (positive) beyond the hysteresis threshold.
                        // Can be disabled with meridian_flip_meridian_trigger_enabled
                        // to rely solely on the winding-based trigger above.
                        const bool meridian_crossed =
                            config_.safety_config.meridian_flip_meridian_trigger_enabled &&
                            !meridian_flipped_ &&
                            ha > config_.safety_config.meridian_flip_hysteresis_degrees;

                        // Skip the flip entirely when the complementary Dec
                        // (180° − Dec) would fall outside the configured Dec soft
                        // limits — e.g. a ±90°-limited mount tracking a near-pole
                        // object, where Dec 89.75° would complement to 90.25°.  In
                        // that case the mount simply keeps tracking through the
                        // meridian (the HA axis is not limited at the pole).
                        if (!meridian_flip_pending_ && !meridian_flip_in_progress_ &&
                            (meridian_crossed || winding_exceeded)) {
                            const double dec_gear_chk = decGear();
                            // Fold the raw axis reading to the canonical sky
                            // declination [-90°, +90°] (same rule as the display and
                            // the soft-limit check).  The Dec axis can sit in the
                            // "over the pole" branch where raw = 180° - Dec (e.g.
                            // raw 124.07° means Dec +55.93°); comparing the raw value
                            // made the near-pole / Dec-limit checks reject a valid
                            // flip ("Meridian flip suppressed ... outside Dec limits").
                            const double folded_dec_chk =
                                foldDecLike(axis2_position_ / dec_gear_chk);
                            const double flipped_dec_chk =
                                flipDecAxisValue(folded_dec_chk,
                                                 config_.safety_config.meridian_flip_dec_mode);
                            // Near the celestial pole the hour angle is nearly
                            // undefined, so a meridian flip degenerates into a
                            // meaningless (and error-prone) ~180° HA swing.  A
                            // near-pole target (e.g. Polaris, Dec≈89°) does not
                            // meaningfully cross the meridian — keep tracking
                            // through it instead of flipping.
                            const bool near_pole =
                                std::abs(folded_dec_chk) >
                                config_.safety_config.meridian_flip_max_dec_deg;
                            const bool flip_feasible = !near_pole &&
                                flipped_dec_chk >= config_.safety_config.soft_limit_axis2_min - 1e-9 &&
                                flipped_dec_chk <= config_.safety_config.soft_limit_axis2_max + 1e-9;

                            if (flip_feasible) {
                                // Compute AND validate the targets before arming the
                                // flip: an unreachable target must never be queued
                                // (2026-11-21: a flip was sent to HA=3 633 565° and
                                // Dec=132.7°, i.e. 28 revolutions away and outside the
                                // ±95° Dec range, and timed out into ERROR).
                                computeFlipTargets();
                                if (!flip_targets_valid_) {
                                    if (tracking_iteration_count_ % 100 == 0) {
                                        MOUNT_LOG_WARN("Meridian flip NOT scheduled: computed target is "
                                                       "unreachable (HA={:.2f}°, Dec={:.2f}° telescope) — "
                                                       "tracking continues, plan a manual flip or unwind",
                                                       flip_ha_target_ / haGear(),
                                                       foldDecLike(flip_dec_target_ / decGear()));
                                    }
                                } else {
                                    meridian_flip_pending_ = true;
                                    meridian_flip_pending_time_ = std::chrono::steady_clock::now();
                                    // P1-5: during the configured flip delay the mount
                                    // keeps tracking at the sidereal rate (15°/h =
                                    // 0.25°/min), so the HA axis keeps winding toward
                                    // the soft limit.  Only honour the delay when the
                                    // remaining cable headroom covers the delay drift
                                    // plus the deceleration zone plus a 1° margin;
                                    // otherwise flip immediately.
                                    const double delay_deg =
                                        std::max(0.0, config_.safety_config.meridian_flip_delay_minutes) * 0.25;
                                    const double decel_deg =
                                        std::max(0.0, config_.safety_config.soft_limit_deceleration_degrees);
                                    const double limit_in_dir = (winding_axis1 >= 0.0)
                                        ? config_.safety_config.soft_limit_axis1_max
                                        : -config_.safety_config.soft_limit_axis1_min;
                                    const double reserve = delay_deg + decel_deg + 1.0;
                                    meridian_flip_immediate_ =
                                        (std::abs(winding_axis1) + reserve > limit_in_dir);
                                    MOUNT_LOG_INFO("Meridian flip pending ({}): HA={:.2f}°, "
                                                   "winding_axis1={:.1f}° (limit {:.1f}°, headroom {:.1f}°), "
                                                   "delay={:.1f}min{} (tracking and imaging must pause for the flip)",
                                             winding_exceeded ? "winding limit" : "meridian crossing",
                                             ha, winding_axis1, max_winding_axis1,
                                             limit_in_dir - std::abs(winding_axis1),
                                             config_.safety_config.meridian_flip_delay_minutes,
                                             meridian_flip_immediate_
                                                 ? " — SKIPPED (not enough cable headroom, flipping immediately)"
                                                 : "");
                                }
                            } else {
                                // P0-3: a suppressed flip is safety-relevant — surface
                                // it as a WARN (throttled to once per minute) instead of
                                // a DEBUG line that is invisible at the production log
                                // level.
                                const auto now_warn = std::chrono::steady_clock::now();
                                const bool due =
                                    (last_flip_suppressed_warn_ == std::chrono::steady_clock::time_point{}) ||
                                    (std::chrono::duration<double>(now_warn - last_flip_suppressed_warn_).count() >= 60.0);
                                if (due) {
                                    last_flip_suppressed_warn_ = now_warn;
                                    MOUNT_LOG_WARN("Meridian flip suppressed: {} — flipped Dec={:.4f}° outside Dec limits [{:.1f}, {:.1f}] (Dec={:.4f}°, HA={:.2f}°, winding={:.1f}°)",
                                             near_pole
                                                 ? "target is near the celestial pole (|Dec| > 85°)"
                                                 : "flipped Dec outside the Dec limits",
                                             flipped_dec_chk,
                                             config_.safety_config.soft_limit_axis2_min,
                                             config_.safety_config.soft_limit_axis2_max,
                                             folded_dec_chk, ha, winding_axis1);
                                }
                            }
                        }
                        
                        // Execute pending flip after delay has elapsed
                        if (meridian_flip_pending_ && !meridian_flip_in_progress_) {
                            auto now = std::chrono::steady_clock::now();
                            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                now - meridian_flip_pending_time_).count();
                            double delay_seconds = config_.safety_config.meridian_flip_delay_minutes * 60.0;
                            // P1-5: cut the delay short if the HA winding reaches the
                            // safe stop threshold while waiting (or if the delay was
                            // already skipped when the flip was armed).
                            const double winding_now = axis1_position_ / ha_gear_mf;
                            const double limit_in_dir = (winding_now >= 0.0)
                                ? config_.safety_config.soft_limit_axis1_max
                                : -config_.safety_config.soft_limit_axis1_min;
                            const double stop_safe = limit_in_dir -
                                std::max(0.0, config_.safety_config.soft_limit_deceleration_degrees) - 1.0;
                            if (meridian_flip_immediate_ || std::abs(winding_now) >= stop_safe) {
                                delay_seconds = 0.0;
                            }
                            
                            if (elapsed >= delay_seconds) {
                                // Initiate the flip: transition to MERIDIAN_FLIP state
                                state_ = MountStatus::State::MERIDIAN_FLIP;
                                meridian_flip_in_progress_ = true;
                                meridian_flip_triggered_ = true;
                                flip_start_time_ = now;
                                flip_targets_sent_ = false;
                                meridian_flip_immediate_ = false;
                                
                                computeFlipTargets();
                                
                                // Save original tracking RA/Dec for resume after flip.
                                // axis1_position_ is in servo degrees; divide by gear_ratio for telescope HA.
                                double jd_flip = core::AstronomicalCalculations::getCurrentJulianDate();
                                double lst_flip = core::AstronomicalCalculations::calculateLST(jd_flip, config_.mount_config.longitude);
                                double ha_hours_flip = axis1_position_ / 15.0 / haGear();
                                flip_original_ra_ = lst_flip - ha_hours_flip;
                                while (flip_original_ra_ < 0.0) flip_original_ra_ += 24.0;
                                while (flip_original_ra_ >= 24.0) flip_original_ra_ -= 24.0;
                                flip_original_dec_ = axis2_position_;
                                
                                MOUNT_LOG_INFO("Meridian flip initiated: HA target={:.2f}°, Dec target={:.2f}°",
                                         flip_ha_target_, flip_dec_target_);
                                
                                meridian_flip_pending_ = false;
                            }
                        }

                        // P0-3: no-flip safety net.  When no flip can be armed
                        // (near-pole target, unreachable flipped Dec, rejected
                        // axis-2 winding, ...) the HA axis keeps winding and used
                        // to die in the hard soft-limit ERROR.  Stop tracking
                        // cleanly one degree before the end of the deceleration
                        // zone instead: the mount goes IDLE with a recorded reason
                        // so the operator can re-home, unwind or slew away.
                        if (!meridian_flip_pending_ && !meridian_flip_in_progress_ &&
                            config_.safety_config.soft_limits_enabled) {
                            const double winding_now = axis1_position_ / ha_gear_mf;
                            const double limit_in_dir = (winding_now >= 0.0)
                                ? config_.safety_config.soft_limit_axis1_max
                                : -config_.safety_config.soft_limit_axis1_min;
                            const double stop_at = limit_in_dir -
                                std::max(0.0, config_.safety_config.soft_limit_deceleration_degrees) - 1.0;
                            if (std::abs(winding_now) >= stop_at) {
                                MOUNT_LOG_WARN("HA winding {:.1f}° reached the no-flip stop threshold {:.1f}° "
                                               "(limit {:.1f}°, no meridian flip available) — stopping tracking "
                                               "before the soft limit",
                                               winding_now, stop_at, limit_in_dir);
                                // No CAN I/O or callbacks while state_mutex_ is held:
                                // the exit handler detects the self-stop (tracking_active_
                                // still true) and halts the drives / notifies clients
                                // outside the lock.
                                {
                                    std::lock_guard<std::shared_mutex> rlk(*rate_mutex_);
                                    axis1_rate_ = 0.0;
                                    axis2_rate_ = 0.0;
                                }
                                state_ = MountStatus::State::IDLE;
                                error_message_.clear();
                                noteCommandReason(
                                    "HA winding limit reached — tracking stopped before the soft limit "
                                    "(no meridian flip possible for this target); re-home, unwind or slew away");
                                break;
                            }
                        }
                    }
                }
                
                // If in MERIDIAN_FLIP state, execute the flip slew (step-by-step in this loop)
                if (state_ == MountStatus::State::MERIDIAN_FLIP && meridian_flip_in_progress_) {
                    // Check flip timeout — if the flip takes >120s, transition to ERROR.
                    // This prevents the mount from being stuck in MERIDIAN_FLIP forever due to
                    // hardware stall, limit obstruction, or numerical convergence failure.
                    auto flip_elapsed = std::chrono::steady_clock::now() - flip_start_time_;
                    double timeout_s = config_.safety_config.meridian_flip_timeout_seconds;
                    if (flip_elapsed > std::chrono::duration<double>(timeout_s)) {
                        MOUNT_LOG_ERROR("Meridian flip timed out after {:.1f}s (timeout={:.0f}s) — "
                                 "axis1: {:.2f}°→{:.2f}°, axis2: {:.2f}°→{:.2f}°",
                                 std::chrono::duration<double>(flip_elapsed).count(), timeout_s,
                                 axis1_position_, flip_ha_target_,
                                 axis2_position_, flip_dec_target_);
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Meridian flip timed out: mount unable to reach flip position within " +
                                         std::to_string(static_cast<int>(timeout_s)) + "s";
                        meridian_flip_in_progress_ = false;
                        break;
                    }
                    
                    // Send the flip targets to the drive.  Re-send the SAME
                    // (idempotent) absolute target periodically: the flip used to
                    // publish a single RPDO2/SDO frame, and one lost frame left the
                    // drive tracking the old target at sidereal rate while d1 stayed
                    // pinned at 180° until the 120 s timeout.  Re-sending the
                    // identical absolute target does NOT restart the profile ramp
                    // (only advancing/incremental targets do), so this is safe.
                    // The drive's internal profile generator handles acceleration,
                    // cruise, and deceleration.
                    const auto now_flip_send = std::chrono::steady_clock::now();
                    const bool flip_resend_due =
                        !flip_targets_sent_ ||
                        std::chrono::duration<double>(now_flip_send - flip_target_sent_time_).count() >= 0.5;
                    if (flip_resend_due) {
                        flip_targets_sent_ = true;
                        flip_target_sent_time_ = now_flip_send;
                        if (hal_axis1_motor_ && hal_axis2_motor_) {
                            // HAL path — defer the actual CANopen/HAL setPosition
                            // to I/O Block 2b so state_mutex_ is NOT held across
                            // blocking CAN I/O.  A hung drive can stall SDO
                            // exchanges for seconds; holding state_mutex_ across
                            // them would stall getStatus()/stop() and freeze the
                            // INDI driver.  Snapshot the targets here instead.
                            snap_flip_targets_pending = true;
                            snap_flip_ha_target = flip_ha_target_;
                            snap_flip_dec_target = flip_dec_target_;
                        } else {
                            // No hardware — simulation only. Immediately set positions
                            // to flip targets so the flip completes in one iteration.
                            // NOTE: state_mutex_ is already held by the tracking loop
                            // at this point (the enclosing MERIDIAN_FLIP block runs
                            // inside the tracking loop's lock scope). Do NOT acquire
                            // it again — that would deadlock on a non-recursive mutex.
                            axis1_position_ = flip_ha_target_ + home_offset_axis1_;
                            axis2_position_ = flip_dec_target_ + home_offset_axis2_;
                            raw_servo_axis1_position_ = flip_ha_target_ + home_offset_axis1_;
                            raw_servo_axis2_position_ = flip_dec_target_ + home_offset_axis2_;
                        }
                    }

                    // If HAL is driving, check if the motors report
                    // target_reached and update internal positions accordingly.
                    // For simulated interfaces that report target_reached
                    // immediately, this allows the flip to complete even though
                    // axis1_position_ hasn't physically changed.
                    bool hal_targets_reached = false;
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        try {
                            const bool reached1 = hal_axis1_motor_->targetReached();
                            const bool reached2 = hal_axis2_motor_->targetReached();
                            hal_targets_reached = reached1 && reached2;
                            if (hal_targets_reached) {
                                // Flip targets are raw drive-frame values; internal
                                // positions live in the home-offset-adjusted frame.
                                axis1_position_ = flip_ha_target_ + home_offset_axis1_;
                                axis2_position_ = flip_dec_target_ + home_offset_axis2_;
                                raw_servo_axis1_position_ = flip_ha_target_ + home_offset_axis1_;
                                raw_servo_axis2_position_ = flip_dec_target_ + home_offset_axis2_;
                            }
                        } catch (const std::exception&) {
                            // Ignore
                        }
                    }

                    // Compute distance to flip targets (servo degrees) from the
                    // PHYSICAL drive position.  flip targets are raw drive-frame
                    // values, while axisN_position_ is home-offset-adjusted; mixing
                    // the two frames left a residual equal to the fractional part of
                    // the home offset and broke the completion detection.
                    double d1 = 0.0, d2 = 0.0;
                    bool have_flip_dist = false;
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        try {
                            d1 = flip_ha_target_ - applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                            d2 = flip_dec_target_ - applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                            have_flip_dist = std::isfinite(d1) && std::isfinite(d2);
                        } catch (const std::exception&) {
                            // Fall through to the internal-position estimate.
                        }
                    }
                    if (!have_flip_dist) {
                        d1 = flip_ha_target_ - (axis1_position_ - home_offset_axis1_);
                        d2 = flip_dec_target_ - (axis2_position_ - home_offset_axis2_);
                    }

                    // Normalize d1 to shortest path in servo degrees
                    double ha_gear_flip = haGear();
                    double dec_gear_flip = decGear();
                    double full_turn_ha = 360.0 * ha_gear_flip;
                    double full_turn_dec = 360.0 * dec_gear_flip;
                    while (d1 > full_turn_ha / 2.0) d1 -= full_turn_ha;
                    while (d1 < -full_turn_ha / 2.0) d1 += full_turn_ha;
                    while (d2 > full_turn_dec / 2.0) d2 -= full_turn_dec;
                    while (d2 < -full_turn_dec / 2.0) d2 += full_turn_dec;

                    // Position tolerance in servo degrees
                    double tol_servo = config_.mount_config.position_tolerance * ha_gear_flip;
                    bool reached = (std::abs(d1) <= tol_servo && std::abs(d2) <= tol_servo);

                    // Log progress every ~1s (every 50 iterations at 20ms)
                    if (++flip_log_counter_ % 50 == 0 || reached) {
                        MOUNT_LOG_INFO("Flip in progress: d1={:.1f} d2={:.1f} a1={:.1f} a2={:.1f} t1={:.1f} t2={:.1f}",
                                 d1, d2, axis1_position_, axis2_position_, flip_ha_target_, flip_dec_target_);
                    }

                    if (reached) {
                        // Flip slew complete
                        pier_side_ = -1; // West pier after flip
                        meridian_flipped_ = true;
                        meridian_flip_in_progress_ = false;
                        state_ = MountStatus::State::TRACKING;
                        flip_soft_limit_cooldown_ = 10;  // Skip soft limit check for 10 iterations (~200ms)
                        flip_completed_ = true;

                        // The HA/Dec discontinuity of a flip invalidates the
                        // previous astronomical corrections.  Prime them again so
                        // the next iteration applies the new absolute corrections
                        // instead of a large (new − pre-flip) delta jump.
                        corrections_primed_ = false;
                        last_nutation_correction_axis1_ = 0.0;
                        last_nutation_correction_axis2_ = 0.0;
                        last_tpoint_correction_axis1_ = 0.0;
                        last_tpoint_correction_axis2_ = 0.0;
                        last_refraction_correction_axis1_ = 0.0;
                        last_refraction_correction_axis2_ = 0.0;
                        accumulated_correction_axis1_ = 0.0;
                        accumulated_correction_axis2_ = 0.0;

                        // The HA/Dec discontinuity of a flip also invalidates the
                        // target-jump diagnostics (Pkt 10/12): reset them so the
                        // first post-flip tracking update is not clamped or logged
                        // against the pre-flip target — the flip legitimately moves
                        // HA ~180° and Dec to 180°-Dec.
                        prev_ha_target_log_ = 0.0;
                        has_prev_ha_target_log_ = false;
                        prev_dec_target_log_ = 0.0;
                        has_prev_dec_target_log_ = false;

                        // Set axis targets to flip targets (now matching current position)
                        axis1_target_ = flip_ha_target_;
                        axis2_target_ = flip_dec_target_;

                        // Sync the internal positions to the flip targets in the
                        // home-offset-adjusted frame.  The targetReached() branch
                        // above may not have fired on the same iteration (the
                        // distance check now gates completion independently), and
                        // the post-flip RA recomputation below relies on a correct
                        // axis1_position_.
                        axis1_position_ = flip_ha_target_ + home_offset_axis1_;
                        axis2_position_ = flip_dec_target_ + home_offset_axis2_;
                        raw_servo_axis1_position_ = flip_ha_target_ + home_offset_axis1_;
                        raw_servo_axis2_position_ = flip_dec_target_ + home_offset_axis2_;

                        // Update the celestial tracking target to the post-flip
                        // pier side.  The tracking loop computes
                        // HA = LST - tracking_target_ra_hours_ and then selects
                        // the shortest-path HA equivalent; leaving the pre-flip
                        // RA here makes it pick the pre-flip equivalent (12h
                        // away) and command a 180° RA rotation back to the
                        // pre-flip side — the "uncontrolled rotation after
                        // meridian flip" symptom.
                        {
                            const double ha_gear_mf = haGear();
                            const double jd_mf = core::AstronomicalCalculations::getCurrentJulianDate();
                            const double lst_mf = core::AstronomicalCalculations::calculateLST(
                                jd_mf, config_.mount_config.longitude);
                            // axis1_position_ already holds the post-flip HA
                            // (flip_ha_target_), in the same reference the
                            // tracking loop uses for current_ha_hours.
                            const double post_flip_ha_hours = axis1_position_ / (ha_gear_mf * 15.0);
                            double effective_ra = lst_mf - post_flip_ha_hours;
                            effective_ra = std::fmod(effective_ra, 24.0);
                            if (effective_ra < 0.0) effective_ra += 24.0;
                            tracking_target_ra_hours_ = effective_ra;
                            MOUNT_LOG_INFO("Meridian flip: tracking RA updated to {:.6f}h "
                                           "(post-flip HA={:.4f}°)",
                                           effective_ra, post_flip_ha_hours * 15.0);
                        }

                        // Re-initialize Kalman filter with post-flip positions.
                        // The meridian flip causes a discontinuous jump in axis positions
                        // (HA flips by ~12h, Dec wraps to 180°-Dec), so the KF's internal
                        // state would be stale. Resetting with high covariance lets it
                        // quickly converge to the new tracking regime.
                        if (position_kf_) {
                            position_kf_->init(axis1_position_, axis2_position_,
                                               config_.mount_config.process_noise, config_.mount_config.measurement_noise);
                        }
                        
                        MOUNT_LOG_INFO("Meridian flip complete: HA={:.2f}°, Dec={:.2f}°, pier_side={}",
                                 axis1_position_, axis2_position_, pier_side_);
                    } else if (flip_log_counter_ % 50 == 0) {
                        // Throttled (same cadence as the reached branch above):
                        // this branch runs on every calc iteration while the flip
                        // is incomplete and used to flood the journal at ~50 Hz.
                        MOUNT_LOG_INFO("Flip in progress: d1={:.1f} d2={:.1f} a1={:.1f} a2={:.1f} t1={:.1f} t2={:.1f}",
                                 d1, d2, axis1_position_, axis2_position_, flip_ha_target_, flip_dec_target_);
                    }
                }
                
                // Snapshot values needed for I/O operations after lock release.
                snap_rate_1 = current_rate_1;
                snap_rate_2 = current_rate_2;
                snap_rate_factor = rate_factor;
                snap_tracking_accel = config_.mount_config.tracking_acceleration;
                {
                    // env_mutex_ is level 1 in the lock hierarchy (below state_mutex_),
                    // and setEnvironmentalParams() never acquires state_mutex_, so this
                    // nested shared_lock cannot create a lock cycle.  Guards against a
                    // data race with setEnvironmentalParams() (called from the gRPC thread).
                    std::shared_lock<std::shared_mutex> env_lock(*env_mutex_);
                    snap_temperature = env_temperature_;
                }
                is_tracking = (state_ == MountStatus::State::TRACKING);

                // P1.6: detect drive "operation enabled" flicker during tracking.
                if (is_tracking && hal_axis1_motor_ && hal_axis2_motor_) {
                    const bool en0 = hal_axis1_motor_->isEnabled();
                    const bool en1 = hal_axis2_motor_->isEnabled();
                    for (int ax = 0; ax < 2; ++ax) {
                        const bool enabled = (ax == 0) ? en0 : en1;
                        if (enabled == last_drive_enabled_[ax]) {
                            if (drive_enable_flicker_count_[ax] > 0) {
                                --drive_enable_flicker_count_[ax];
                            }
                        } else {
                            last_drive_enabled_[ax] = enabled;
                            ++drive_enable_flicker_count_[ax];
                        }
                    }
                    if (drive_enable_flicker_count_[0] >= 5 ||
                        drive_enable_flicker_count_[1] >= 5) {
                        MOUNT_LOG_ERROR("Drive enable flicker during tracking "
                                        "(axis1_en={} axis2_en={}) — stopping",
                                        en0, en1);
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Drive enable flicker — drive stopped responding";
                        break;
                    }
                }
                
                // For EQUATORIAL position-mode tracking, capture the celestial
                // target and current LST so we can compute new position targets
                // outside the lock.
                // IMPORTANT: These must ASSIGN to the outer-scope variables
                // (declared at the top of the tracking loop), NOT re-declare
                // them.  A re-declaration ("double snap_target_ra = ...")
                // shadows the outer variable — the inner one goes out of scope
                // at the closing brace, and the position-update code below
                // uses the outer (zero-initialized) copy, causing the drive
                // to target RA=0h Dec=0° instead of the actual celestial
                // target.  This produces uncontrolled max-speed slewing.
                snap_target_ra = 0.0;
                snap_target_dec = 0.0;
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    // Use the celestial target coordinates stored by startTracking().
                    // These are fixed RA/Dec of the object being tracked; the
                    // position-update block below computes HA = LST - RA at the
                    // current sidereal time, which correctly advances the mount
                    // at the sidereal rate.
                    //
                    // IMPORTANT: Do NOT recompute snap_target_ra from axis1_target_
                    // (e.g. snap_target_ra = lst - axis1_target_/(15*gear)) on
                    // every iteration.  That would anchor the target to the
                    // original HA, cancelling out the LST advance and stalling
                    // the tracking position.
                    snap_target_ra = tracking_target_ra_hours_;
                    snap_target_dec = tracking_target_dec_deg_;
                    
                    const double ha_gear = haGear();
                    const double dec_gear = decGear();
                    // Store current axis targets for the I/O block below
                    snap_pos_target_axis1_ = axis1_target_;
                    snap_pos_target_axis2_ = axis2_target_;
                } else if (config_.mount_config.mount_type == config::MountType::CASUAL) {
                    // CASUAL also stores the celestial target (set in the
                    // startTracking() CASUAL branch) so the position-mode update
                    // can re-anchor the mount to the true sky position each cycle
                    // (closed loop), instead of integrating open-loop rates.
                    snap_target_ra = tracking_target_ra_hours_;
                    snap_target_dec = tracking_target_dec_deg_;
                } else if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
                    // ALT_AZ now stores the equatorial target derived from the
                    // requested (alt, az) in startTracking(), so the position-mode
                    // and velocity-mode updates can close the loop against the true
                    // sky position instead of integrating open-loop rates.
                    snap_target_ra = tracking_target_ra_hours_;
                    snap_target_dec = tracking_target_dec_deg_;
                }
                }   // state_mutex_ scope ends, lock released
                
                // Handle HAL safety error: take lock briefly to set error state.
                // The I/O-bound safety monitor check was done outside the lock above;
                // only the state transition needs the mutex, minimizing hold time.
                if (hal_safety_error) {
                    {
                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                        state_ = MountStatus::State::ERROR;
                        error_message_ = hal_safety_error_msg;
                    }
                    break;
                }
                
                // ---- I/O Block 2b: Meridian flip targets (outside state_mutex_) ----
                // The flip targets were snapshotted under state_mutex_ in the flip
                // block above.  The actual CANopen/HAL setPosition runs here without
                // state_mutex_ so a slow/retrying SDO exchange does not stall
                // getStatus()/stop().
                if (snap_flip_targets_pending) {
                    snap_flip_targets_pending = false;
                    if (config_.tracking_config.split_tracking_loop) {
                        publishFlipCommand(snap_flip_ha_target, snap_flip_dec_target);
                        MOUNT_LOG_INFO("Flip targets queued for io thread: axis1={:.2f}°, axis2={:.2f}°",
                                 snap_flip_ha_target, snap_flip_dec_target);
                    } else {
                        try {
                            if (hal_axis1_motor_ && hal_axis2_motor_) {
                                const bool ok1 = hal_axis1_motor_->setPosition(snap_flip_ha_target,
                                    config_.mount_config.max_slew_rate, config_.mount_config.slew_acceleration);
                                const bool ok2 = hal_axis2_motor_->setPosition(snap_flip_dec_target,
                                    config_.mount_config.max_slew_rate, config_.mount_config.slew_acceleration);
                                if (!ok1 || !ok2) {
                                    MOUNT_LOG_WARN("Flip command FAILED (axis1_ok={} axis2_ok={} "
                                                   "axis1={:.2f}° axis2={:.2f}°) — drive may be "
                                                   "executing a stale target",
                                                   ok1, ok2, snap_flip_ha_target, snap_flip_dec_target);
                                } else {
                                    MOUNT_LOG_INFO("Flip targets sent to HAL: axis1={:.2f}°, axis2={:.2f}°",
                                             snap_flip_ha_target, snap_flip_dec_target);
                                }
                            }
                        } catch (const std::exception& e) {
                            MOUNT_LOG_WARN("HAL motor error during meridian flip: {}", e.what());
                        }
                    }
                }
                
                // ---- I/O Block 3: Motor control updates (outside state_mutex_) ----
                if (is_tracking) {
                    if (config_.mount_config.mount_type == config::MountType::EQUATORIAL &&
                        usePositionTrackingMode()) {
                        // ── EQUATORIAL position-mode tracking (default) ────
                        if (!pos_mode_logged_) {
                            MOUNT_LOG_INFO("Tracking mode: POSITION (equatorial_tracking_velocity_mode=false)");
                            pos_mode_logged_ = true;
                        }
                        // EQUATORIAL position-mode correction scope (§4.1):
                        // applyEquatorialCorrections() applies the incremental
                        // nutation / TPOINT / refraction corrections to the INTERNAL
                        // axis1/2_position_ state AND accumulates them into
                        // accumulated_correction_axis1/2_.  The accumulated
                        // time-varying correction is folded into the drive target
                        // below so the corrections actually reach the motor instead
                        // of remaining diagnostic-only.  The one-time absolute TPOINT
                        // offset is already absorbed by the startTracking() inversion;
                        // the accumulated delta carries only the time-varying
                        // component (HA/altitude/temperature dependent).  ALT_AZ /
                        // CASUAL close this loop via true-sky recomputation each update.
                        // Recompute the celestial target and send a new
                        // setPositionTarget at the configured cadence
                        // (tracking_pos_update_hz, default 10 Hz).  The interval
                        // is derived from the calc frequency so the cadence is
                        // maintained regardless of calc_update_hz or the legacy
                        // tracking_update_ms.  The drive PID smoothly tracks the
                        // advancing target between updates.
                        const int calc_hz = config_.tracking_config.split_tracking_loop
                            ? std::max(1, config_.tracking_config.calc_update_hz)
                            : 1000 / std::max(1, config_.tracking_config.tracking_update_ms);
                        const int pos_update_hz = std::max(1, config_.tracking_config.tracking_pos_update_hz);
                        const size_t POS_UPDATE_INTERVAL = std::max<size_t>(1, calc_hz / pos_update_hz);
                        if (tracking_iteration_count_ - last_pos_update_iter_ >= POS_UPDATE_INTERVAL) {
                            last_pos_update_iter_ = tracking_iteration_count_;
                            
                            // Compute new HA = LST - RA, then axis1 target in servo degrees.
                            // Add a lead so the target is always slightly ahead of the
                            // actual position.  Without the lead the drive reaches the target
                            // before the next update arrives, producing stop-start oscillation.
                            double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                            double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);

                            // Profile velocity = configurable factor × sidereal servo rate.
                            const double ha_gear = haGear();
                            const double sidereal_servo_rate = 0.004178074 * ha_gear;
                            const double pos_vel_factor = config_.mount_config.tracking_pos_velocity_factor > 0.0
                                ? config_.mount_config.tracking_pos_velocity_factor : 1.0;
                            const double pos_vel_margin = config_.mount_config.tracking_pos_velocity_margin > 0.0
                                ? config_.mount_config.tracking_pos_velocity_margin : 1.0;

                            // Actual configured celestial tracking rates for this
                            // session (servo deg/s), computed by startTracking() for
                            // the active mode (SIDEREAL/SOLAR/LUNAR/CUSTOM).  Position
                            // target advancement must follow these rates instead of a
                            // hardcoded sidereal rate — otherwise CUSTOM drift rates
                            // are ignored and the Dec axis never moves in CUSTOM mode.
                            const double tracking_rate_cap_adv = trackingRateCap(sidereal_servo_rate);
                            const double advance_rate_axis1 = std::min(
                                (std::abs(axis1_rate_) > 1e-12 ? std::abs(axis1_rate_) : sidereal_servo_rate) * snap_rate_factor,
                                tracking_rate_cap_adv);
                            const double ha_rate_hours_per_sec = advance_rate_axis1 / (15.0 * ha_gear);

                            // The lead must exceed pos_vel × update_interval, otherwise the
                            // drive catches up to the fixed target and stalls between updates
                            // (the stop-start sawtooth).  Use the MEASURED interval since the
                            // previous update so a slow loop (heavier than the nominal
                            // tracking_update_ms) automatically gets a large enough lead.
                            const double nominal_update_s = static_cast<double>(POS_UPDATE_INTERVAL) / calc_hz;
                            double measured_update_s = nominal_update_s;
                            if (last_pos_update_time_.time_since_epoch().count() != 0) {
                                measured_update_s = std::chrono::duration<double>(now - last_pos_update_time_).count();
                            }
                            // Clamp the measured interval: a stale clock (session
                            // gap, scheduler stall, suspend/resume) must never
                            // produce an unbounded position lead.  Ten nominal
                            // intervals is ample headroom for a busy loop without
                            // ever commanding a multi-degree lead jump.
                            measured_update_s = std::min(measured_update_s, nominal_update_s * 10.0);
                            last_pos_update_time_ = now;
                            const double configured_lead_s = config_.mount_config.tracking_pos_lead_seconds > 0.0
                                ? config_.mount_config.tracking_pos_lead_seconds : 0.5;
                            // NOTE (deliberate systematic offset): the drive is commanded
                            // to a position AHEAD of the true sidereal target by
                            // POS_LEAD_SECONDS.  This trades a constant on-sky pointing
                            // lead (≈ lead_s × 15″/s in hour angle) for continuous motion
                            // without the stop-start "sawtooth" that occurs when the
                            // drive catches up to a fixed target between updates.
                            // Clamp the adaptive lead to the configured maximum so a
                            // slow loop can never command an unbounded systematic
                            // pointing offset (§4.7).
                            const double max_lead_s =
                                config_.mount_config.tracking_pos_max_lead_seconds > 0.0
                                    ? config_.mount_config.tracking_pos_max_lead_seconds : 2.0;
                            // Self-tuned lead: start from the configured value, then
                            // adapt to the observed drive lag (see below).
                            if (adaptive_lead_s_ <= 0.0) adaptive_lead_s_ = configured_lead_s;
                            const double base_lead_s =
                                std::max(configured_lead_s, pos_vel_factor * measured_update_s + 0.25);
                            const double POS_LEAD_SECONDS = std::min(
                                max_lead_s,
                                std::max(adaptive_lead_s_, base_lead_s));

                            double ha_hours = lst - snap_target_ra + POS_LEAD_SECONDS * ha_rate_hours_per_sec;
                            while (ha_hours > 12.0) ha_hours -= 24.0;
                            while (ha_hours < -12.0) ha_hours += 24.0;
                            
                            const double dec_gear = decGear();
                            
                            // Keep the HA target in the same 24h window as the
                            // initial target computed by startTracking(), which
                            // selects the HA equivalent nearest to the current
                            // axis position (shortest path).  startTracking() can
                            // produce a target outside [-12h, +12h] (e.g. +13h
                            // instead of -11h) to avoid a full revolution; if this
                            // loop re-normalizes it back into [-12h, +12h], the
                            // drive is commanded to a position 24h (one full RA
                            // revolution) away and the mount chases the RA axis
                            // instead of settling on the object.
                            //
                            // Unwrap the freshly-computed HA relative to the
                            // PREVIOUS TARGET's 24h window, NOT the physical drive
                            // position.  Anchoring to raw_servo_axis1_position_
                            // coupled the astronomical frame to the servo counter,
                            // so every counter wrap / rewind / home-offset change
                            // made the commanded target jump by whole turns.  The
                            // astronomical HA (lst − RA + lead) advances
                            // monotonically; unwrapping it against the previous
                            // target keeps that monotonic advance while preserving
                            // the shortest-path window chosen at startTracking().
                            const double prev_ha_hours = (axis1_target_ + home_offset_axis1_) / (ha_gear * 15.0);
                            double ha_delta = ha_hours - prev_ha_hours;
                            while (ha_delta > 12.0) ha_delta -= 24.0;
                            while (ha_delta < -12.0) ha_delta += 24.0;
                            // P0-4: apply the soft-limit deceleration factor to the HA
                            // target advance itself.  Scaling only the velocity command
                            // (or the lead term below) was ineffective in position mode:
                            // the target is recomputed from LST − RA every update and
                            // overwrote the throttle, so the axis kept advancing at the
                            // full sidereal rate through the deceleration zone.
                            if (config_.safety_config.soft_limits_enabled &&
                                smoothed_rate_factor_ < 1.0) {
                                ha_delta *= std::clamp(smoothed_rate_factor_, 0.0, 1.0);
                            }
                            ha_hours = prev_ha_hours + ha_delta;
                            
                            // Targets are RAW servo degrees, matching startTracking():
                            // raw = telescope_deg * gear - home_offset.  Without the
                            // home_offset subtraction the drive is commanded to a
                            // wrong absolute position (e.g. Dec offset by the park
                            // offset), causing the Dec axis to keep rotating.
                            double new_axis1_target = ha_hours * 15.0 * ha_gear - home_offset_axis1_;

                            // Dec target: advance at the configured Dec tracking rate
                            // (servo deg/s).  SIDEREAL/SOLAR/LUNAR have axis2_rate_ == 0,
                            // so Dec stays fixed as before.  CUSTOM with a non-zero Dec
                            // drift rate now moves the Dec axis in position mode.  The
                            // target is advanced incrementally (not recomputed from the
                            // live drive position) so a CUSTOM Dec drift does not form a
                            // feedback loop.
                            double new_axis2_target = axis2_target_;
                            if (std::abs(axis2_rate_) > 1e-12) {
                                const double dec_advance_rate = std::min(
                                    std::abs(axis2_rate_) * snap_rate_factor, tracking_rate_cap_adv);
                                const double advance_s = measured_update_s + configured_lead_s;
                                new_axis2_target = axis2_target_ +
                                    std::copysign(dec_advance_rate, axis2_rate_) * advance_s;
                                axis2_target_ = new_axis2_target;
                            }

                            // Guard against non-finite targets before they reach the
                            // drive.  A NaN/Inf target (e.g. from a corrupted TPOINT
                            // model feeding tracking_target_ra_hours_) would be sent
                            // verbatim to the CANopen drive and can cause uncontrolled
                            // axis motion.
                            if (!std::isfinite(new_axis1_target) ||
                                !std::isfinite(new_axis2_target)) {
                                MOUNT_LOG_ERROR("Non-finite tracking position target "
                                                "(axis1={}, axis2={}) — position update skipped",
                                                new_axis1_target, new_axis2_target);
                                continue;
                            }
                            
                            // Position-mode profile velocity, computed PER AXIS from
                            // each axis' actual tracking rate and scaled by the
                            // configurable margin.  Clamp to the configured
                            // tracking-rate limit so the drive never overshoots the
                            // required tracking speed.  Axis 2 falls back to 0 (Dec
                            // stationary in equatorial mode) when its rate is ~0.
                            const double tracking_rate_cap = trackingRateCap(sidereal_servo_rate);
                            const double base_rate_axis1 = std::abs(axis1_rate_) > 1e-12
                                ? std::abs(axis1_rate_)
                                : sidereal_servo_rate;
                            const double base_rate_axis2 = std::abs(axis2_rate_) > 1e-12
                                ? std::abs(axis2_rate_)
                                : 0.0;
                            double pos_vel_axis1 = std::clamp(base_rate_axis1 * pos_vel_margin * snap_rate_factor,
                                                              0.0, tracking_rate_cap);
                            double pos_vel_axis2 = std::clamp(base_rate_axis2 * pos_vel_margin * snap_rate_factor,
                                                              0.0, tracking_rate_cap);
                            // During the initial "Slew & Track" slew the drive may
                            // still be far from the target. Keep the configured slew
                            // velocity until it is close; switching to the slow tracking
                            // profile too early would decelerate a long in-progress
                            // slew to ~1.5× sidereal speed and make the mount appear
                            // not to move toward a distant object.
                            double act1 = 0.0, act2 = 0.0;
                            bool have_act = false;
                            if (config_.mount_config.max_slew_rate > 0.0) {
                                try {
                                    if (hal_axis1_motor_ && hal_axis2_motor_ &&
                                        hal_axis1_motor_->isEnabled() &&
                                        hal_axis2_motor_->isEnabled()) {
                                        act1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                                        act2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                                        have_act = std::isfinite(act1) && std::isfinite(act2);
                                    }
                                } catch (const std::exception& e) {
                                    MOUNT_LOG_DEBUG("Tracking pos-vel distance read: {}", e.what());
                                }
                            }

                            // Physical reference anchor in the SAME frame as
                            // new_axis1_target_ (raw drive position, home offset
                            // NOT added).  getActualPosition() already returns
                            // that frame; raw_servo_axis* is stored with the
                            // home offset ADDED (see refreshPositionsFromHAL),
                            // so subtract it back when the direct read is
                            // unavailable.  One consistent reference is used for
                            // the re-wrap, the velocity selection and the safety
                            // guard — mixing frames either rejects valid targets
                            // or, with a large home offset, admits a target a
                            // full turn away from the physical drive.
                            double ref1 = raw_servo_axis1_position_ - home_offset_axis1_;
                            double ref2 = raw_servo_axis2_position_ - home_offset_axis2_;
                            if (have_act) {
                                ref1 = act1;
                                ref2 = act2;
                            }

                            // Self-tune the position lead (§4.7): drive_lag_s is
                            // how far the physical drive sits behind the commanded
                            // target, in sidereal seconds.  If it has nearly caught
                            // up it would stall between updates (stop-start), so
                            // raise the lead; if it lags beyond the configured
                            // maximum, lower it.  Always stays within
                            // [configured_lead_s, max_lead_s].
                            const double drive_lag_s =
                                (new_axis1_target - ref1) / sidereal_servo_rate;
                            if (drive_lag_s < configured_lead_s * 0.5) {
                                adaptive_lead_s_ = std::min(max_lead_s, adaptive_lead_s_ + 0.01);
                            } else if (drive_lag_s > max_lead_s) {
                                adaptive_lead_s_ = std::max(configured_lead_s, adaptive_lead_s_ - 0.01);
                            }

                            // Keep the commanded RA target in the same multi-turn
                            // window as the physical drive, but shift it only by WHOLE
                            // turns so the absolute LST target (and its lead) survives.
                            // The previous shortest-path wrap re-anchored the target to
                            // the drive's current position, which cancelled the lead and
                            // disconnected the tracking rate from the sidereal rate.
                            // Dec is wrapped by WHOLE turns only (see below): the
                            // pier-side-resolved telescope Dec is preserved, while the
                            // multi-turn window is re-anchored to the physical drive.
                            {
                                const double full_turn1 = 360.0 * ha_gear;
                                const double target_tel1 =
                                    (new_axis1_target + home_offset_axis1_) / ha_gear;
                                const bool target_within_limits =
                                    target_tel1 >= config_.safety_config.soft_limit_axis1_min - 1e-9 &&
                                    target_tel1 <= config_.safety_config.soft_limit_axis1_max + 1e-9;
                                // P0-2 follow-up: only re-anchor the target to the drive's
                                // multi-turn window when the target would otherwise lie
                                // outside the allowed winding range.  When the target is
                                // already inside the limits (e.g. the low-winding equivalent
                                // picked by startTracking/slewToEquatorial), re-wrapping it
                                // to the nearest turn of the *drive* would undo that choice
                                // and re-introduce the winding ratchet.
                                if (!config_.safety_config.soft_limits_enabled ||
                                    !target_within_limits) {
                                    const double turns1 =
                                        std::round((new_axis1_target - ref1) / full_turn1);
                                    new_axis1_target -= turns1 * full_turn1;
                                }

                                // Pkt 10: log large HA target jumps between
                                // consecutive tracking updates (object switch,
                                // pier-side re-resolution, or RA-singularity
                                // jitter near the celestial pole).  During
                                // sidereal tracking HA advances only ~15°/h, so a
                                // jump >2° telescope pinpoints the source of the
                                // HA-axis desync / following-error fault.
                                if (has_prev_ha_target_log_) {
                                    const double ha_jump_tel =
                                        (new_axis1_target - prev_ha_target_log_) /
                                        std::max(ha_gear, 1.0);
                                    if (std::abs(ha_jump_tel) > 2.0) {
                                        MOUNT_LOG_WARN("HA target jump: prev={:.2f}° new={:.2f}° "
                                                       "delta={:.2f}° telescope | drive_ref={:.2f}° (servo)",
                                                       prev_ha_target_log_, new_axis1_target,
                                                       ha_jump_tel, ref1);
                                    }
                                }
                                // Pkt 12: clamp the per-update HA target jump so the
                                // drive is never commanded a multi-degree step when
                                // the near-pole RA resolution flips between degenerate
                                // solutions.  The clamp is far above the sidereal
                                // per-update advance (~0.0004°), so normal tracking
                                // is unaffected.
                                if (has_prev_ha_target_log_) {
                                    const double max_ha_jump = 2.0 * std::max(ha_gear, 1.0);
                                    const double ha_jump = new_axis1_target - prev_ha_target_log_;
                                    if (std::abs(ha_jump) > max_ha_jump) {
                                        new_axis1_target =
                                            prev_ha_target_log_ + std::copysign(max_ha_jump, ha_jump);
                                    }
                                }
                                prev_ha_target_log_ = new_axis1_target;
                                has_prev_ha_target_log_ = true;

                                // Dec is stationary during equatorial tracking, but the
                                // fixed target computed by startTracking() can land in a
                                // different multi-turn window than the physical drive when
                                // home_offset_axis2_ is large (e.g. a drive whose "set
                                // origin" did not actually zero the counter).  Shift it by
                                // WHOLE Dec turns (360° telescope × dec_gear) so the
                                // resolved telescope Dec is preserved while the absolute
                                // servo gap to the drive can never exceed half a Dec turn —
                                // otherwise the drive chases the distant absolute target at
                                // max slew rate ("Dec-axis position desync" runaway).
                                if (have_act) {
                                    const double full_turn2 = 360.0 * dec_gear;
                                    const double turns2 =
                                        std::round((new_axis2_target - ref2) / full_turn2);
                                    new_axis2_target -= turns2 * full_turn2;
                                }

                                // Diagnostics: log large Dec target jumps between
                                // consecutive tracking updates (object switch, pier-side
                                // re-resolution, TPOINT correction).  During sidereal
                                // tracking the Dec target is otherwise constant, so a
                                // jump >1° telescope pinpoints the source of a Dec desync.
                                if (has_prev_dec_target_log_) {
                                    const double dec_jump_tel =
                                        (new_axis2_target - prev_dec_target_log_) /
                                        std::max(dec_gear, 1.0);
                                    if (std::abs(dec_jump_tel) > 1.0) {
                                        MOUNT_LOG_WARN("Dec target jump: prev={:.2f}° new={:.2f}° "
                                                       "delta={:.2f}° telescope | drive_ref={:.2f}° (servo)",
                                                       prev_dec_target_log_, new_axis2_target,
                                                       dec_jump_tel, ref2);
                                    }
                                }
                                prev_dec_target_log_ = new_axis2_target;
                                has_prev_dec_target_log_ = true;

                                // During the initial "Slew & Track" the drive may still
                                // be far from the target — keep the configured slew
                                // velocity until it is close.
                                const double close1 = std::max(config_.mount_config.position_tolerance, 0.05) * std::max(ha_gear, 1.0) * 4.0;
                                const double close2 = std::max(config_.mount_config.position_tolerance, 0.05) * std::max(dec_gear, 1.0) * 4.0;
                                // Catch-up velocity with HYSTERESIS and a continuous
                                // profile.  The previous hard threshold switched the
                                // commanded velocity from the sidereal base (~1.5°/s)
                                // straight to |residual| (≥144°/s at the boundary) —
                                // a ~100× jump that made the drive overshoot and pump
                                // a limit-cycle oscillation around the target (0.5–1°
                                // on RA).  Enter catch-up only above close, exit only
                                // below close/2, and scale only the EXCESS over the
                                // threshold so the velocity ramps continuously from the
                                // tracking base instead of stepping.
                                const double catch_res1 = std::abs(new_axis1_target - ref1);
                                const double catch_res2 = std::abs(new_axis2_target - ref2);

                                // Position-mode velocity controller.  The
                                // commanded target intentionally leads the true
                                // sky position by POS_LEAD_SECONDS; treating that
                                // lead as an error would realise the full
                                // systematic pointing offset, so subtract the
                                // lead angle and regulate only the TRUE tracking
                                // error (stall recovery, load changes, ...).
                                const double track_lead_axis1 =
                                    POS_LEAD_SECONDS * advance_rate_axis1;
                                double track_lead_axis2 = 0.0;
                                if (std::abs(axis2_rate_) > 1e-12) {
                                    const double dec_adv_rate = std::min(
                                        std::abs(axis2_rate_) * snap_rate_factor,
                                        tracking_rate_cap_adv);
                                    track_lead_axis2 =
                                        std::copysign(dec_adv_rate, axis2_rate_) *
                                        configured_lead_s;
                                }
                                const double track_err_axis1 = std::max(
                                    0.0, catch_res1 - std::abs(track_lead_axis1));
                                const double track_err_axis2 = std::max(
                                    0.0, catch_res2 - std::abs(track_lead_axis2));

                                // Profile velocity = base tracking rate (the
                                // drive never falls behind and never stops)
                                // PLUS a proportional term that closes a real
                                // residual within kTrackLagTimeConstantS.  The
                                // term is additive, not max(): a 3-4° servo lag
                                // divided by 3 s is smaller than the base
                                // tracking rate, so max() would leave the lag
                                // uncorrected.  Replaces the fixed
                                // tracking_pos_velocity_margin, which either
                                // stopped the drive (margin > 1) or could not
                                // recover a stall (margin == 1).
                                constexpr double kTrackLagTimeConstantS = 3.0;
                                constexpr double kTrackLagDeadbandServoDeg = 0.10;
                                if (have_act) {
                                    const auto profileVelocity =
                                        [&](double base_rate, double err_servo) {
                                            double v = base_rate;
                                            if (err_servo > kTrackLagDeadbandServoDeg) {
                                                v += err_servo /
                                                     kTrackLagTimeConstantS;
                                            }
                                            return std::clamp(
                                                v * snap_rate_factor, 0.0,
                                                tracking_rate_cap);
                                        };
                                    pos_vel_axis1 = profileVelocity(
                                        base_rate_axis1, track_err_axis1);
                                    pos_vel_axis2 = profileVelocity(
                                        base_rate_axis2, track_err_axis2);
                                }
                                // Pkt 11: a large tracking residual is only a fault when
                                // it PERSISTS without shrinking.  A one-time initial
                                // offset (object re-target, auto-track after calibration,
                                // or the "Slew & Track" approach) closes through the
                                // bounded catch-up velocity below, so it must not trip
                                // the guard.  Only a stagnant or growing residual above
                                // ~30° telescope (lost frame, stalled drive) escalates
                                // to stop + ERROR.  The "shrinking" test uses a small
                                // per-update threshold because the catch-up acceleration
                                // is gentle and closes the residual slowly at first.
                                if (have_act) {
                                    const double max_residual_tel = 30.0;
                                    const double res1_tel = catch_res1 / std::max(ha_gear, 1.0);
                                    const double res2_tel = catch_res2 / std::max(dec_gear, 1.0);
                                    const double res_max = std::max(res1_tel, res2_tel);
                                    if (res_max <= max_residual_tel) {
                                        large_residual_count_ = 0;
                                        last_large_residual_ = 0.0;
                                    } else if (std::isfinite(last_large_residual_) &&
                                               res_max < last_large_residual_ - 0.005) {
                                        // Closing — reset the escalation counter.
                                        large_residual_count_ = 0;
                                        last_large_residual_ = res_max;
                                    } else {
                                        ++large_residual_count_;
                                        last_large_residual_ = res_max;
                                    }
                                    if (large_residual_count_ > 150) {
                                        MOUNT_LOG_ERROR("Tracking residual too large "
                                                        "(axis1={:.2f}° axis2={:.2f}° telescope, >{:.0f}°, "
                                                        "persisting) — stopping instead of catch-up.",
                                                        res1_tel, res2_tel, max_residual_tel);
                                        publishStop();
                                        {
                                            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                                            if (state_ == MountStatus::State::TRACKING ||
                                                state_ == MountStatus::State::MERIDIAN_FLIP) {
                                                state_ = MountStatus::State::ERROR;
                                                error_message_ = "Tracking residual too large — re-slew required";
                                            }
                                        }
                                        tracking_active_ = false;
                                        break;
                                    }
                                }
                                if (catch_res1 > close1) {
                                    catchup_active_axis1_ = true;
                                } else if (catch_res1 < close1 * 0.5) {
                                    catchup_active_axis1_ = false;
                                }
                                if (catch_res2 > close2) {
                                    catchup_active_axis2_ = true;
                                } else if (catch_res2 < close2 * 0.5) {
                                    catchup_active_axis2_ = false;
                                }
                                // Exact-stop catch-up velocity with distance-scaled
                                // acceleration (same as startTracking): small residuals
                                // stay near tracking_acceleration (gentle), large
                                // residuals ramp the acceleration toward
                                // Constant catch-up acceleration.  The previous
                                // distance-scaled acceleration (ramping from
                                // tracking_acceleration to slew_acceleration) made
                                // the profile jerk into the drive and contributed
                                // to the following-error fault near the pole.  A
                                // fixed, gentle acceleration with a bounded
                                // velocity cap (below) gives a clean triangular/
                                // trapezoidal profile.
                                const double catchup_acc_cap =
                                    config_.mount_config.tracking_catchup_acceleration > 0.0
                                        ? config_.mount_config.tracking_catchup_acceleration
                                        : config_.mount_config.tracking_acceleration;
                                const double catch_acc1 =
                                    std::min(config_.mount_config.tracking_acceleration,
                                             catchup_acc_cap);
                                const double catch_acc2 = catch_acc1;
                                const double catchup_factor =
                                    config_.mount_config.tracking_catchup_velocity_factor > 0.0
                                        ? config_.mount_config.tracking_catchup_velocity_factor
                                        : 1.0;
                                const double catchup_vel_cap = std::min(
                                    config_.mount_config.max_slew_rate,
                                    std::max(1.0, config_.mount_config.max_tracking_rate) *
                                        catchup_factor);
                                if (catchup_active_axis1_) {
                                    pos_vel_axis1 = std::max(pos_vel_axis1,
                                        exactStopVelocity(catch_res1, catch_acc1, catchup_vel_cap));
                                }
                                if (catchup_active_axis2_) {
                                    pos_vel_axis2 = std::max(pos_vel_axis2,
                                        exactStopVelocity(catch_res2, catch_acc2, catchup_vel_cap));
                                }
                                // Guide pulses execute at the 0.5x sidereal guide
                                // rate.  Override the position-command velocity with
                                // |tracking rate + guide rate| for the pulse duration
                                // so PHD2 sees the correction promptly (the tracking
                                // position-profile velocity is far too slow for
                                // guiding).  The direction is set by the shifted
                                // position target; this sets only the speed.
                                if (snap_guide_remaining_1 > 0.0 && std::abs(snap_guide_rate_1) > 1e-12) {
                                    pos_vel_axis1 = std::clamp(std::abs(snap_rate_1 + snap_guide_rate_1),
                                                               0.0, config_.mount_config.max_slew_rate);
                                }
                                if (snap_guide_remaining_2 > 0.0 && std::abs(snap_guide_rate_2) > 1e-12) {
                                    pos_vel_axis2 = std::clamp(std::abs(snap_rate_2 + snap_guide_rate_2),
                                                               0.0, config_.mount_config.max_slew_rate);
                                }

                                // P0.2: fail fast when the Dec axis is commanded to
                                // chase a target MORE than half a Dec turn away at well
                                // above the tracking rate.  The whole-turn wrap above
                                // (only applied when the drive position is readable)
                                // bounds a legitimate Slew & Track Dec residual to half
                                // a turn (≤180° telescope); anything beyond that can
                                // only result from a corrupt home offset / lost frame
                                // and would make the drive spin for minutes.  Stop
                                // instead of letting it flood the bus.
                                {
                                    const double dec_gear_guard = std::max(dec_gear, 1.0);
                                    const double max_track_tel =
                                        std::max(config_.mount_config.max_tracking_rate, 0.01);
                                    const double pos_vel2_tel = pos_vel_axis2 / dec_gear_guard;
                                    if (pos_vel2_tel > max_track_tel * 3.0 &&
                                        catch_res2 > 180.0 * dec_gear_guard) {
                                        MOUNT_LOG_ERROR("Dec-axis runaway during tracking "
                                                        "(vel2={:.1f}°/s telescope, residual={:.1f}° "
                                                        "telescope) — stopping. Re-home the mount "
                                                        "before tracking again.",
                                                        pos_vel2_tel,
                                                        catch_res2 / dec_gear_guard);
                                        publishStop();
                                        {
                                            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                                            if (state_ == MountStatus::State::TRACKING ||
                                                state_ == MountStatus::State::MERIDIAN_FLIP) {
                                                state_ = MountStatus::State::ERROR;
                                                error_message_ = "Dec-axis runaway — re-home required";
                                            }
                                        }
                                        tracking_active_ = false;
                                        break;
                                    }
                                }
                            }

                            // Hard safety against corrupt/cascading targets: a
                            // tracking position target must never jump more than
                            // a sane distance from the last known physical drive
                            // position.  This prevents the "RA axis spins many
                            // full turns" symptom when the internal position
                            // desyncs from the drive (e.g. after a position-rewind
                            // or an encoders_absolute restart).  Legitimate
                            // Slew & Track moves are ≤180° telescope on either
                            // axis, so a 360° HA / 180° Dec window is safe.
                            {
                                // ref1/ref2 are trustworthy only when they come from a
                                // live motor read (have_act).  When an axis is disabled
                                // its cached position is stale and must not be used to
                                // re-anchor targets or to judge desync.
                                const bool trust_ref = have_act;
                                if (trust_ref) {
                                    // Whole-turn drift was already re-anchored above;
                                    // the values here are the remaining FRACTIONAL
                                    // offsets.  After whole-turn wrapping a legitimate
                                    // "Slew & Track" Dec move can still be up to ~180°
                                    // telescope away and SHRINKS every update as the
                                    // drive approaches; a corrupt home-offset fractional
                                    // part (or a stalled Dec drive) leaves it stagnant.
                                    // Only count desync while the residual is NOT
                                    // shrinking, otherwise a normal Dec slew longer than
                                    // a few seconds trips the false "re-home required"
                                    // stop ("Dec-axis position desync persisted").
                                    const double residual1 = new_axis1_target - ref1;
                                    const double residual2 = new_axis2_target - ref2;
                                    const double max_frac_ha  = 180.0 * ha_gear;  // half turn
                                    const double max_frac_dec = 5.0 * dec_gear;   // 5° telescope
                                    if (std::abs(residual1) > max_frac_ha) {
                                        // RA periodic axis: re-anchor to the physical drive.
                                        new_axis1_target = ref1;
                                    }
                                    const bool dec_residual_shrinking =
                                        std::isfinite(last_dec_residual_) &&
                                        std::abs(residual2) < std::abs(last_dec_residual_) - 1.0;
                                    last_dec_residual_ = residual2;
                                    if (std::abs(residual2) > max_frac_dec && !dec_residual_shrinking) {
                                        if (++dec_desync_count_ > 30) {
                                            MOUNT_LOG_ERROR("Dec-axis fractional desync persisted "
                                                            "(residual={:.2f}° servo) — stopping. "
                                                            "Re-home the mount before tracking again.",
                                                            residual2);
                                            publishStop();
                                            {
                                                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                                                if (state_ == MountStatus::State::TRACKING ||
                                                    state_ == MountStatus::State::MERIDIAN_FLIP) {
                                                    state_ = MountStatus::State::ERROR;
                                                    error_message_ =
                                                        "Dec-axis position desync — re-home required";
                                                }
                                            }
                                            tracking_active_ = false;
                                            break;
                                        }
                                        // P0.2: earlier, explicit warnings at fixed
                                        // thresholds before the ERROR at >30.
                                        if (dec_desync_count_ == 5 ||
                                            dec_desync_count_ == 15 ||
                                            dec_desync_count_ == 25) {
                                            MOUNT_LOG_WARN("Dec-axis desync detected (residual={:.2f}° "
                                                           "servo, count={}) — continuing; re-home if "
                                                           "persistent.",
                                                           residual2, dec_desync_count_);
                                        }
                                    } else {
                                        dec_desync_count_ = 0;
                                    }
                                }
                            }

                            // Apply the persistent guider offset.  Guide corrections
                            // must shift the ABSOLUTE tracking target and stay
                            // applied; otherwise the next recomputed target would
                            // command the drive back and cancel the pulse.
                            new_axis1_target += guider_pos_offset_axis1_;
                            new_axis2_target += guider_pos_offset_axis2_;
                            // Fold the accumulated time-varying astronomical
                            // correction into the commanded target so the
                            // incremental nutation/TPOINT/refraction deltas reach
                            // the drive (§4.1 loop closure).  The correction is
                            // cumulative since the session start / last flip.
                            new_axis1_target += accumulated_correction_axis1_;
                            new_axis2_target += accumulated_correction_axis2_;

                            // Diagnostic: log tracking target vs actual drive position
                            // every ~10 position updates (~1 s at ≥10 Hz) to detect drive lag.
                            diag_log_counter_++;
                            const bool diag_log = (diag_log_counter_ % 10 == 0);

                            try {
                                bool pos_ok = false;
                                if (config_.tracking_config.split_tracking_loop) {
                                    // Publish the target; the io thread emits it at
                                    // io_update_hz (fire-and-forget PDO when enabled).
                                    publishPositionCommand(new_axis1_target, new_axis2_target, pos_vel_axis1, pos_vel_axis2);
                                    pos_ok = true;
                                } else if (hal_axis1_motor_ && hal_axis2_motor_) {
                                    // Use the tracking acceleration (not the slew
                                    // acceleration) so the drive ramps gently between
                                    // position-target updates instead of overshooting the
                                    // stepped target (the 2-3" RA sawtooth symptom).
                                    bool ok1 = hal_axis1_motor_->setPosition(new_axis1_target, pos_vel_axis1, config_.mount_config.tracking_acceleration);
                                    bool ok2 = hal_axis2_motor_->setPosition(new_axis2_target, pos_vel_axis2, config_.mount_config.tracking_acceleration);
                                    pos_ok = ok1 && ok2;
                                } else {
                                    // Simulated tracking — position targets are
                                    // accepted and the loop advances positions
                                    // via the Kalman filter.
                                    pos_ok = true;
                                }

                                if (diag_log) {
                                    // Log the drive position in the SAME frame as the
                                    // target (raw drive frame, home offset NOT added).
                                    // raw_servo_axis* is stored with the home offset
                                    // ADDED, so comparing it against the raw target made
                                    // the Delta field show the home offset (~11 turns for
                                    // the STM42M persisted multi-turn counter) and looked
                                    // like a runaway even though the drive tracked fine.
                                    double drv1 = ref1;
                                    double drv2 = ref2;
                                    // Read motor status to detect faults
                                    bool en0 = hal_axis1_motor_ ? hal_axis1_motor_->isEnabled() : false;
                                    bool en1 = hal_axis2_motor_ ? hal_axis2_motor_->isEnabled() : false;
                                    bool err0 = hal_axis1_motor_ ? hal_axis1_motor_->inErrorState() : false;
                                    bool err1 = hal_axis2_motor_ ? hal_axis2_motor_->inErrorState() : false;
                                    MOUNT_LOG_INFO("Tracking target: axis1={:.2f}° axis2={:.2f}° "
                                                   "| Drive pos: axis1={:.2f}° axis2={:.2f}° "
                                                   "| Delta: axis1={:.2f}° axis2={:.2f}° "
                                                   "| HA lead={:.1f}s vel1={:.4f} vel2={:.4f}°/s OK={} "
                                                   "| Drive: en={}/{} fault={}/{}",
                                                   new_axis1_target, new_axis2_target,
                                                   drv1, drv2,
                                                   new_axis1_target - drv1, new_axis2_target - drv2,
                                                   POS_LEAD_SECONDS, pos_vel_axis1, pos_vel_axis2, pos_ok,
                                                   en0, en1, err0, err1);

                                    // Drive-stall detection: the drive can report
                                    // "enabled, no fault" while its 0x6064/0x606C position
                                    // feedback is frozen (degraded CANopen/PDO).  The
                                    // commanded target then advances but the physical drive
                                    // never moves, so the object drifts away while the
                                    // tracking loop looks healthy.  Detect the frozen
                                    // feedback and fail fast instead of drifting silently.
                                    {
                                        const auto now_stall = std::chrono::steady_clock::now();
                                        // A large target jump between two checks is a
                                        // COMMANDED step (new object, meridian flip,
                                        // guider pulse, TPOINT/flexure correction), not
                                        // evidence of a stalled drive.  Restart the
                                        // observation window so the drive gets a full
                                        // settle time.  This is coordinate-system
                                        // agnostic: an EQUATORIAL mount with imperfect
                                        // polar alignment, refraction or flexure has a
                                        // non-zero Dec correction exactly like CUSTOM.
                                        //
                                        // The same applies to EVERY applied guider
                                        // correction, whatever its size: PHD2's RA
                                        // calibration pulse train cancels the sidereal
                                        // advance, so over a 10 s window the target
                                        // creeps only ~3.85° while the drive follows and
                                        // is pulled back by each pulse (net movement
                                        // ~0.35°).  The old step-size threshold (>5°
                                        // servo) no longer caught the 1:1-scaled pulses
                                        // (0.4–0.6° servo each), so the detector falsely
                                        // latched ERROR "Drive stall — position feedback
                                        // frozen" during calibration.  Restart the window
                                        // on every correction instead.
                                        const int64_t guider_ms =
                                            last_guider_correction_ms_.load(std::memory_order_relaxed);
                                        const bool guider_step =
                                            (guider_ms != last_stall_guide_ms_);
                                        const double step1 = stall_check_initialized_
                                            ? std::abs(new_axis1_target - last_seen_target1_) : 0.0;
                                        const double step2 = stall_check_initialized_
                                            ? std::abs(new_axis2_target - last_seen_target2_) : 0.0;
                                        constexpr double kStallStepResetAxis1ServoDeg = 5.0;
                                        constexpr double kStallStepResetAxis2ServoDeg = 0.2;  // ~2" telescope
                                        const bool commanded_step =
                                            (step1 > kStallStepResetAxis1ServoDeg) ||
                                            (step2 > kStallStepResetAxis2ServoDeg) ||
                                            guider_step;

                                        if (!stall_check_initialized_) {
                                            stall_check_initialized_ = true;
                                            last_stall_drive1_ = drv1;
                                            last_stall_drive2_ = drv2;
                                            last_stall_target1_ = new_axis1_target;
                                            last_stall_target2_ = new_axis2_target;
                                            last_stall_check_ = now_stall;
                                            last_stall_guide_ms_ = guider_ms;
                                        } else if (commanded_step) {
                                            // Restart the window: the target just stepped
                                            // or a guider correction was applied.
                                            last_stall_drive1_ = drv1;
                                            last_stall_drive2_ = drv2;
                                            last_stall_target1_ = new_axis1_target;
                                            last_stall_target2_ = new_axis2_target;
                                            last_stall_check_ = now_stall;
                                            last_stall_guide_ms_ = guider_ms;
                                        } else {
                                            const double elapsed =
                                                std::chrono::duration<double>(now_stall - last_stall_check_).count();
                                            if (elapsed >= 10.0) {
                                                const double moved1 = drv1 - last_stall_drive1_;
                                                const double moved2 = drv2 - last_stall_drive2_;
                                                // Only arm the detector for an axis whose
                                                // COMMANDED TARGET actually advanced.  A
                                                // small Dec correction can command 0.05-
                                                // 0.07 dps while the 0.1758° feedback
                                                // quantum leaves the 10 s displacement
                                                // below 0.5°; that is quantisation, not a
                                                // frozen drive.  A genuine stall always has
                                                // a moving target and a stationary drive.
                                                const double target_moved1 =
                                                    std::abs(new_axis1_target - last_stall_target1_);
                                                const double target_moved2 =
                                                    std::abs(new_axis2_target - last_stall_target2_);
                                                // Final pointing residual in servo degrees.
                                                // A Dec correction inside the drive's
                                                // positioning window (a few arcsec) must
                                                // never stop the session; only a real
                                                // tracking error does.  0.5° servo = 5".
                                                const double residual1 =
                                                    std::abs(new_axis1_target - drv1);
                                                const double residual2 =
                                                    std::abs(new_axis2_target - drv2);
                                                constexpr double kStallMinDecResidualServoDeg = 0.5;
                                                const bool ra_stalled =
                                                    (target_moved1 > 0.5) &&
                                                    (pos_vel_axis1 > 0.05) &&
                                                    (std::abs(moved1) < 0.5);
                                                const bool dec_stalled =
                                                    (target_moved2 > 0.5) &&
                                                    (residual2 > kStallMinDecResidualServoDeg) &&
                                                    (pos_vel_axis2 > 0.05) &&
                                                    (std::abs(moved2) < 0.5);
                                                if (ra_stalled || dec_stalled) {
                                                    MOUNT_LOG_ERROR("Drive stall during tracking "
                                                                    "(RA moved {:.2f}°, Dec moved {:.2f}° in "
                                                                    "{:.0f}s; target moved {:.2f}°/{:.2f}°, "
                                                                    "residual {:.2f}°/{:.2f}°, "
                                                                    "vel {:.3f}/{:.3f}°/s) — position "
                                                                    "feedback frozen. Stopping.",
                                                                    moved1, moved2, elapsed,
                                                                    target_moved1, target_moved2,
                                                                    residual1, residual2,
                                                                    pos_vel_axis1, pos_vel_axis2);
                                                    publishStop();
                                                    {
                                                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                                                        if (state_ == MountStatus::State::TRACKING ||
                                                            state_ == MountStatus::State::MERIDIAN_FLIP) {
                                                            state_ = MountStatus::State::ERROR;
                                                            error_message_ = "Drive stall — position feedback frozen";
                                                        }
                                                    }
                                                    tracking_active_ = false;
                                                    break;
                                                }
                                                last_stall_drive1_ = drv1;
                                                last_stall_drive2_ = drv2;
                                                last_stall_target1_ = new_axis1_target;
                                                last_stall_target2_ = new_axis2_target;
                                                last_stall_check_ = now_stall;
                                                last_stall_guide_ms_ = guider_ms;
                                            }
                                        }
                                        last_seen_target1_ = new_axis1_target;
                                        last_seen_target2_ = new_axis2_target;
                                    }
                                } else if (!pos_ok) {
                                    MOUNT_LOG_WARN("Tracking position target FAILED: "
                                                   "axis1={:.2f}° axis2={:.2f}°",
                                                   new_axis1_target, new_axis2_target);
                                }
                            } catch (const std::exception& e) {
                                MOUNT_LOG_WARN("Position update error during tracking: {}", e.what());
                            }
                        }
                    } else if (usePositionTrackingMode()) {
                        // ── ALT_AZ / CASUAL position-mode tracking ─────────
                        if (!alt_az_pos_mode_logged_) {
                            MOUNT_LOG_INFO("Tracking mode: POSITION (ALT_AZ/CASUAL)");
                            alt_az_pos_mode_logged_ = true;
                        }
                        const int calc_hz = config_.tracking_config.split_tracking_loop
                            ? std::max(1, config_.tracking_config.calc_update_hz)
                            : 1000 / std::max(1, config_.tracking_config.tracking_update_ms);
                        const int pos_update_hz = std::max(1, config_.tracking_config.tracking_pos_update_hz);
                        const size_t POS_UPDATE_INTERVAL = std::max<size_t>(1, calc_hz / pos_update_hz);
                        if (tracking_iteration_count_ - last_pos_update_iter_ >= POS_UPDATE_INTERVAL) {
                            last_pos_update_iter_ = tracking_iteration_count_;

                            last_pos_update_time_ = now;

                            double new_axis1_target = 0.0;
                            double new_axis2_target = 0.0;
                            if (config_.mount_config.mount_type == config::MountType::CASUAL) {
                                // Closed-loop target: recompute the absolute
                                // mount-frame position from the tracked celestial
                                // coordinates each update. This anchors the drive
                                // to the true sky position, so small rate errors or
                                // drive lag cannot accumulate into a runaway.
                                double jd_cl = core::AstronomicalCalculations::getCurrentJulianDate();
                                auto [malt_cl, maz_cl] = astro_calc_->equatorialToMountOrientation(
                                    snap_target_ra, snap_target_dec, jd_cl,
                                    mount_orientation_.quaternion,
                                    config_.mount_config.axis_convention);
                                const double ha_gear_cl = haGear();
                                const double dec_gear_cl = decGear();
                                if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                                    double full_turn_cl = 360.0 * ha_gear_cl;
                                    double raw_cl = malt_cl * ha_gear_cl - home_offset_axis1_;
                                    new_axis1_target = wrapShortestPath(raw_cl, axis1_position_ - home_offset_axis1_, full_turn_cl);
                                    const double dec_safe_cl = dec_gear_cl > 0.0 ? dec_gear_cl : 360.0;
                                    new_axis2_target = resolveDecTarget(maz_cl, axis2_position_ / dec_safe_cl) * dec_safe_cl - home_offset_axis2_;
                                } else {
                                    new_axis1_target = malt_cl * ha_gear_cl - home_offset_axis1_;
                                    double full_turn_cl = 360.0 * dec_gear_cl;
                                    double raw_cl = maz_cl * dec_gear_cl - home_offset_axis2_;
                                    new_axis2_target = wrapShortestPath(raw_cl, axis2_position_ - home_offset_axis2_, full_turn_cl);
                                }
                                axis1_target_ = new_axis1_target;
                                axis2_target_ = new_axis2_target;
                            } else {  // ALT_AZ
                                // Closed-loop target: recompute the absolute
                                // horizontal position from the tracked equatorial
                                // coordinates each update.  This anchors the drive
                                // to the true sky position, so small rate errors or
                                // drive lag cannot accumulate into a runaway
                                // (previously the alt/az target was advanced
                                // incrementally, open-loop).  Refraction is applied
                                // consistently with the CASUAL branch and the
                                // ALT_AZ astronomical-corrections block.
                                double jd_cl = core::AstronomicalCalculations::getCurrentJulianDate();
                                auto [alt_cl, az_cl] = astro_calc_->equatorialToHorizontal(
                                    snap_target_ra, snap_target_dec, jd_cl,
                                    config_.safety_config.enable_refraction_correction);
                                const double ha_gear_cl = haGear();
                                const double dec_gear_cl = decGear();
                                new_axis1_target = alt_cl * ha_gear_cl - home_offset_axis1_;
                                new_axis2_target = az_cl * dec_gear_cl - home_offset_axis2_;
                                axis1_target_ = new_axis1_target;
                                axis2_target_ = new_axis2_target;
                            }

                            // Re-wrap the azimuth-like axis (axis2 for ALT_AZ /
                            // CASUAL) to the physical drive's multi-turn window.
                            {
                                const double dec_gear = std::max(decGear(), 1.0);
                                const double full_turn = 360.0 * dec_gear;
                                double ref = raw_servo_axis2_position_ - home_offset_axis2_;
                                double diff = new_axis2_target - ref;
                                diff = std::fmod(diff, full_turn);
                                if (diff > full_turn / 2.0) diff -= full_turn;
                                else if (diff < -full_turn / 2.0) diff += full_turn;
                                new_axis2_target = ref + diff;
                                axis2_target_ = new_axis2_target;
                            }

                            // Clamp the altitude-like axis to the configured soft
                            // limits for ALT_AZ (axis1 = true altitude).
                            if (config_.mount_config.mount_type == config::MountType::ALT_AZ &&
                                config_.safety_config.soft_limits_enabled) {
                                const double alt_gear = std::max(haGear(), 1.0);
                                const double alt_tel = (new_axis1_target + home_offset_axis1_) / alt_gear;
                                const double clamped_alt = std::clamp(
                                    alt_tel,
                                    config_.safety_config.soft_limit_axis1_min,
                                    config_.safety_config.soft_limit_axis1_max);
                                new_axis1_target = clamped_alt * alt_gear - home_offset_axis1_;
                                axis1_target_ = new_axis1_target;
                            }

                            if (!std::isfinite(new_axis1_target) || !std::isfinite(new_axis2_target)) {
                                MOUNT_LOG_ERROR("Non-finite ALT_AZ/CASUAL position target — update skipped");
                                continue;
                            }

                            const double pos_vel_margin = config_.mount_config.tracking_pos_velocity_margin > 0.0
                                ? config_.mount_config.tracking_pos_velocity_margin : 1.0;
                            const double tracking_rate_cap = trackingRateCap(0.004178074 * std::max(haGear(), 1.0));
                            double pos_vel_axis1 = std::clamp(std::abs(snap_rate_1) * pos_vel_margin, 0.0, tracking_rate_cap);
                            double pos_vel_axis2 = std::clamp(std::abs(snap_rate_2) * pos_vel_margin, 0.0, tracking_rate_cap);

                            // Keep the configured slew velocity while still far
                            // from the target (initial "Slew & Track").
                            {
                                const double close1 = std::max(config_.mount_config.position_tolerance, 0.05) * std::max(haGear(), 1.0) * 4.0;
                                const double close2 = std::max(config_.mount_config.position_tolerance, 0.05) * std::max(decGear(), 1.0) * 4.0;
                                double ref1 = raw_servo_axis1_position_ - home_offset_axis1_;
                                double ref2 = raw_servo_axis2_position_ - home_offset_axis2_;
                                // raw_servo_axis* is not refreshed during split-loop
                                // tracking, so prefer the live drive position here.
                                // A stale reference kept the profile at tracking
                                // velocity instead of max slew rate for the initial
                                // "Slew & Track" approach.
                                double live1 = 0.0, live2 = 0.0;
                                if (readActualAxisPositions(live1, live2)) {
                                    ref1 = live1 - home_offset_axis1_;
                                    ref2 = live2 - home_offset_axis2_;
                                }
                                // Hysteresis + continuous catch-up velocity (same
                                // rationale as the equatorial position-mode loop: a
                                // hard threshold produced a ~100× velocity step that
                                // overshot and oscillated around the target).
                                const double catch_res1 = std::abs(new_axis1_target - ref1);
                                const double catch_res2 = std::abs(new_axis2_target - ref2);
                                if (catch_res1 > close1) {
                                    catchup_active_axis1_ = true;
                                } else if (catch_res1 < close1 * 0.5) {
                                    catchup_active_axis1_ = false;
                                }
                                if (catch_res2 > close2) {
                                    catchup_active_axis2_ = true;
                                } else if (catch_res2 < close2 * 0.5) {
                                    catchup_active_axis2_ = false;
                                }
                                // Constant catch-up acceleration (see EQUATORIAL
                                // branch above): clean triangular/trapezoidal
                                // profile, no distance-scaled jerk.
                                const double catchup_acc_cap =
                                    config_.mount_config.tracking_catchup_acceleration > 0.0
                                        ? config_.mount_config.tracking_catchup_acceleration
                                        : config_.mount_config.tracking_acceleration;
                                const double catch_acc1 =
                                    std::min(config_.mount_config.tracking_acceleration,
                                             catchup_acc_cap);
                                const double catch_acc2 = catch_acc1;
                                const double catchup_factor =
                                    config_.mount_config.tracking_catchup_velocity_factor > 0.0
                                        ? config_.mount_config.tracking_catchup_velocity_factor
                                        : 1.0;
                                const double catchup_vel_cap = std::min(
                                    config_.mount_config.max_slew_rate,
                                    std::max(1.0, config_.mount_config.max_tracking_rate) *
                                        catchup_factor);
                                if (catchup_active_axis1_) {
                                    pos_vel_axis1 = std::max(pos_vel_axis1,
                                        exactStopVelocity(catch_res1, catch_acc1, catchup_vel_cap));
                                }
                                if (catchup_active_axis2_) {
                                    pos_vel_axis2 = std::max(pos_vel_axis2,
                                        exactStopVelocity(catch_res2, catch_acc2, catchup_vel_cap));
                                }
                                // Guide pulses execute at the 0.5x sidereal guide
                                // rate.  Override the position-command velocity with
                                // |tracking rate + guide rate| for the pulse duration
                                // so PHD2 sees the correction promptly (the tracking
                                // position-profile velocity is far too slow for
                                // guiding).  The direction is set by the shifted
                                // position target; this sets only the speed.
                                if (snap_guide_remaining_1 > 0.0 && std::abs(snap_guide_rate_1) > 1e-12) {
                                    pos_vel_axis1 = std::clamp(std::abs(snap_rate_1 + snap_guide_rate_1),
                                                               0.0, config_.mount_config.max_slew_rate);
                                }
                                if (snap_guide_remaining_2 > 0.0 && std::abs(snap_guide_rate_2) > 1e-12) {
                                    pos_vel_axis2 = std::clamp(std::abs(snap_rate_2 + snap_guide_rate_2),
                                                               0.0, config_.mount_config.max_slew_rate);
                                }
                            }

                            try {
                                bool pos_ok = false;
                                if (config_.tracking_config.split_tracking_loop) {
                                    publishPositionCommand(new_axis1_target, new_axis2_target, pos_vel_axis1, pos_vel_axis2);
                                    pos_ok = true;
                                } else if (hal_axis1_motor_ && hal_axis2_motor_) {
                                    bool ok1 = hal_axis1_motor_->setPosition(new_axis1_target, pos_vel_axis1, config_.mount_config.tracking_acceleration);
                                    bool ok2 = hal_axis2_motor_->setPosition(new_axis2_target, pos_vel_axis2, config_.mount_config.tracking_acceleration);
                                    pos_ok = ok1 && ok2;
                                } else {
                                    pos_ok = true;
                                }
                                if (!pos_ok) {
                                    MOUNT_LOG_WARN("ALT_AZ/CASUAL position target FAILED: axis1={:.2f}° axis2={:.2f}°",
                                                   new_axis1_target, new_axis2_target);
                                }
                            } catch (const std::exception& e) {
                                MOUNT_LOG_WARN("ALT_AZ/CASUAL position update error: {}", e.what());
                            }
                        }
                    } else if (config_.mount_config.mount_type == config::MountType::EQUATORIAL &&
                               !usePositionTrackingMode()) {
                        // ── EQUATORIAL velocity-mode tracking (experimental) ─
                        if (!vel_mode_logged_) {
                            MOUNT_LOG_INFO("Tracking mode: VELOCITY (equatorial_tracking_velocity_mode=true)");
                            vel_mode_logged_ = true;
                        }
                        // WARNING: Velocity mode relies on the drive's internal
                        // velocity PID (0x606C feedback). On some hardware the
                        // velocity feedback register reports incorrect values,
                        // causing tracking errors. Use position mode by default.
                        //
                        // Use snap_rate_1/snap_rate_2 from the tracking loop
                        // state, which hold the correct rate for the current
                        // tracking mode (SIDEREAL/SOLAR/LUNAR/CUSTOM) as computed
                        // by startTracking().  Previously the hardcoded sidereal
                        // rate was used, ignoring the actual tracking mode.
                        constexpr double EQUAT_VEL_THRESHOLD = 1e-6;
                        double eq_vel_rate_1 = snap_rate_1;
                        double eq_vel_rate_2 = snap_rate_2;

                        // ── Drift correction (velocity feed-forward + slow trim) ──
                        // Pure velocity steering is an open position loop: any
                        // velocity error (drive PID inaccuracy, backlash, slip)
                        // integrates into unbounded position drift.  Every
                        // correction interval, close the loop against the absolute
                        // sky target (HA = LST - RA) recomputed from the tracked
                        // RA/Dec, then trim the velocity command:
                        //     v_cmd = v_nominal + Kp * (sky_target - actual)
                        // The correction is low-bandwidth (every 0.5 s) so it
                        // does not fight the drive's internal velocity loop.
                        if (!drift_correction_initialized_) {
                            double init1 = 0.0, init2 = 0.0;
                            if (readActualAxisPositions(init1, init2)) {
                                drift_correction_initialized_ = true;
                                last_drift_correction_time_ = now;
                            }
                        }

                        if (drift_correction_initialized_) {
                            constexpr double DRIFT_CORRECTION_INTERVAL_S = 0.5;
                            constexpr double DRIFT_KP = 0.5;              // 1/s
                            constexpr double DRIFT_DEADBAND_DEG = 0.005;  // servo deg
                            constexpr double DRIFT_MAX_TRIM_DPS = 1.0;    // servo deg/s
                            double since_corr = std::chrono::duration<double>(now - last_drift_correction_time_).count();
                            if (since_corr >= DRIFT_CORRECTION_INTERVAL_S) {
                                double act1 = 0.0, act2 = 0.0;
                                if (readActualAxisPositions(act1, act2)) {
                                    last_drift_correction_time_ = now;
                                    // Close the loop against the ABSOLUTE sky
                                    // target (HA = LST - RA) rather than only the
                                    // internally integrated reference.  The
                                    // integrated reference inherits any model
                                    // error, so a wrong tracking rate would
                                    // integrate into unbounded drift.
                                    const double jd_eq = core::AstronomicalCalculations::getCurrentJulianDate();
                                    const double lst_eq = core::AstronomicalCalculations::calculateLST(
                                        jd_eq, config_.mount_config.longitude);
                                    const double ha_gear_eq = haGear();
                                    const double dec_gear_eq = decGear();
                                    double ha_hours_eq = lst_eq - snap_target_ra;
                                    while (ha_hours_eq > 12.0) ha_hours_eq -= 24.0;
                                    while (ha_hours_eq < -12.0) ha_hours_eq += 24.0;
                                    // Targets are computed in the TELESCOPE servo
                                    // frame (no home_offset), matching act1/act2 from
                                    // readActualAxisPositions().
                                    const double tgt1_eq = wrapShortestPath(
                                        ha_hours_eq * 15.0 * ha_gear_eq, act1,
                                        360.0 * ha_gear_eq) + guider_pos_offset_axis1_;
                                    const double tgt2_eq = resolveDecTarget(
                                        snap_target_dec, act2 / dec_gear_eq) * dec_gear_eq
                                        + guider_pos_offset_axis2_;
                                    double err1 = tgt1_eq - act1;
                                    double err2 = tgt2_eq - act2;

                                    drift_trim_axis1_ = (std::abs(err1) > DRIFT_DEADBAND_DEG)
                                        ? DRIFT_KP * err1 : 0.0;
                                    drift_trim_axis2_ = (std::abs(err2) > DRIFT_DEADBAND_DEG)
                                        ? DRIFT_KP * err2 : 0.0;

                                    // Clamp the trim so a single bad position read
                                    // cannot command an excessive velocity jump.
                                    if (drift_trim_axis1_ > DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis1_ = DRIFT_MAX_TRIM_DPS;
                                    else if (drift_trim_axis1_ < -DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis1_ = -DRIFT_MAX_TRIM_DPS;
                                    if (drift_trim_axis2_ > DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis2_ = DRIFT_MAX_TRIM_DPS;
                                    else if (drift_trim_axis2_ < -DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis2_ = -DRIFT_MAX_TRIM_DPS;

                                    if (++drift_diag_counter_ % 10 == 0) {
                                        MOUNT_LOG_INFO("Drift correction: err1={:.4f}° err2={:.4f}° "
                                                       "trim1={:.4f}°/s trim2={:.4f}°/s",
                                                       err1, err2, drift_trim_axis1_, drift_trim_axis2_);
                                    }
                                }
                            }
                        }

                        double cmd_rate_1 = eq_vel_rate_1 + drift_trim_axis1_;
                        double cmd_rate_2 = eq_vel_rate_2 + drift_trim_axis2_;
                        
                        // Also send on first iteration (last_sent_rate_* are NaN initially)
                        bool rate_changed = !std::isfinite(last_sent_rate_1_) ||
                                           !std::isfinite(last_sent_rate_2_) ||
                                           (std::abs(cmd_rate_1 - last_sent_rate_1_) > EQUAT_VEL_THRESHOLD) ||
                                           (std::abs(cmd_rate_2 - last_sent_rate_2_) > EQUAT_VEL_THRESHOLD);
                        if (rate_changed) {
                            if (config_.tracking_config.split_tracking_loop) {
                                publishVelocityCommand(cmd_rate_1, cmd_rate_2,
                                                       config_.mount_config.tracking_acceleration);
                                last_sent_rate_1_ = cmd_rate_1;
                                last_sent_rate_2_ = cmd_rate_2;
                            } else {
                                try {
                                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                                        hal_axis1_motor_->setVelocity(cmd_rate_1, config_.mount_config.tracking_acceleration);
                                        hal_axis2_motor_->setVelocity(cmd_rate_2, config_.mount_config.tracking_acceleration);
                                    }
                                    last_sent_rate_1_ = cmd_rate_1;
                                    last_sent_rate_2_ = cmd_rate_2;
                                } catch (const std::exception& e) {
                                    MOUNT_LOG_WARN("Velocity update error during tracking: {}", e.what());
                                }
                            }
                        }
                    } else {
                        // ── ALT_AZ / CASUAL velocity-mode tracking ─────────
                        if (!alt_az_vel_mode_logged_) {
                            MOUNT_LOG_WARN("Tracking mode: VELOCITY (ALT_AZ/CASUAL). "
                                           "Position mode is recommended — velocity mode "
                                           "depends on the drive's velocity feedback.");
                            alt_az_vel_mode_logged_ = true;
                        }
                        // Apply exponential smoothing to rate updates to prevent
                        // abrupt velocity changes that cause mechanical vibration (A5 fix).
                        const double RATE_SMOOTHING_ALPHA = 0.3;
                        const bool first_iteration = !std::isfinite(last_sent_rate_1_) ||
                                                     !std::isfinite(last_sent_rate_2_);
                        double smoothed_rate_1 = first_iteration ? snap_rate_1 : last_sent_rate_1_;
                        double smoothed_rate_2 = first_iteration ? snap_rate_2 : last_sent_rate_2_;
                        // Only smooth if we have a valid previous rate (not NaN from init)
                        if (!first_iteration) {
                            smoothed_rate_1 = last_sent_rate_1_ + RATE_SMOOTHING_ALPHA * (snap_rate_1 - last_sent_rate_1_);
                            smoothed_rate_2 = last_sent_rate_2_ + RATE_SMOOTHING_ALPHA * (snap_rate_2 - last_sent_rate_2_);
                        }

                        // ── Drift correction (position-loop closure) ─────────
                        // Pure velocity steering is an open position loop: any
                        // velocity error (wrong quaternion, refraction frame,
                        // drive PID inaccuracy) integrates into unbounded drift.
                        // Every correction interval, close the loop against the
                        // absolute sky target recomputed from the tracked RA/Dec
                        // (horizontal for ALT_AZ, mount-frame for CASUAL), then
                        // trim the velocity command from the measured drive
                        // position at low bandwidth (every 0.5 s).
                        if (!drift_correction_initialized_) {
                            double init1 = 0.0, init2 = 0.0;
                            if (readActualAxisPositions(init1, init2)) {
                                drift_correction_initialized_ = true;
                                last_drift_correction_time_ = now;
                            }
                        }

                        if (drift_correction_initialized_) {
                            constexpr double DRIFT_CORRECTION_INTERVAL_S = 0.5;
                            constexpr double DRIFT_KP = 0.5;              // 1/s
                            constexpr double DRIFT_DEADBAND_DEG = 0.005;  // servo deg
                            constexpr double DRIFT_MAX_TRIM_DPS = 1.0;    // servo deg/s
                            double since_corr = std::chrono::duration<double>(now - last_drift_correction_time_).count();
                            if (since_corr >= DRIFT_CORRECTION_INTERVAL_S) {
                                double act1 = 0.0, act2 = 0.0;
                                if (readActualAxisPositions(act1, act2)) {
                                    last_drift_correction_time_ = now;
                                    double err1 = 0.0;
                                    double err2 = 0.0;

                                    // For CASUAL, close the loop against the
                                    // ABSOLUTE sky target (recomputed from the
                                    // tracked RA/Dec), not against the internally
                                    // integrated reference. The integrated
                                    // reference inherits drive-lag error and can
                                    // run away when the drive does not execute the
                                    // commanded velocity exactly.
                                    if (config_.mount_config.mount_type == config::MountType::CASUAL) {
                                        double jd_v = core::AstronomicalCalculations::getCurrentJulianDate();
                                        auto [malt_v, maz_v] = astro_calc_->equatorialToMountOrientation(
                                            snap_target_ra, snap_target_dec, jd_v,
                                            mount_orientation_.quaternion,
                                            config_.mount_config.axis_convention);
                                        const double ha_gear_v = haGear();
                                        const double dec_gear_v = decGear();
                                        // Targets in TELESCOPE servo frame (no
                                        // home_offset), matching act1/act2.
                                        double tgt1 = 0.0, tgt2 = 0.0;
                                        if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                                            double full_v = 360.0 * ha_gear_v;
                                            tgt1 = wrapShortestPath(malt_v * ha_gear_v, act1, full_v);
                                            const double dec_safe_v = dec_gear_v > 0.0 ? dec_gear_v : 360.0;
                                            tgt2 = resolveDecTarget(maz_v, act2 / dec_safe_v) * dec_safe_v;
                                        } else {
                                            tgt1 = malt_v * ha_gear_v;
                                            double full_v = 360.0 * dec_gear_v;
                                            tgt2 = wrapShortestPath(maz_v * dec_gear_v, act2, full_v);
                                        }
                                        err1 = tgt1 - act1;
                                        err2 = tgt2 - act2;
                                    } else if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
                                        // Close the loop against the absolute
                                        // horizontal target recomputed from the
                                        // tracked RA/Dec each correction.  This
                                        // removes the model-error integration the
                                        // integrated reference inherited.
                                        double jd_v = core::AstronomicalCalculations::getCurrentJulianDate();
                                        auto [alt_v, az_v] = astro_calc_->equatorialToHorizontal(
                                            snap_target_ra, snap_target_dec, jd_v,
                                            config_.safety_config.enable_refraction_correction);
                                        const double ha_gear_v = haGear();
                                        const double dec_gear_v = decGear();
                                        const double tgt1 = alt_v * ha_gear_v;
                                        const double tgt2 = wrapShortestPath(
                                            az_v * dec_gear_v, act2,
                                            360.0 * dec_gear_v);
                                        err1 = tgt1 - act1;
                                        err2 = tgt2 - act2;
                                    }

                                    drift_trim_axis1_ = (std::abs(err1) > DRIFT_DEADBAND_DEG)
                                        ? DRIFT_KP * err1 : 0.0;
                                    drift_trim_axis2_ = (std::abs(err2) > DRIFT_DEADBAND_DEG)
                                        ? DRIFT_KP * err2 : 0.0;

                                    if (drift_trim_axis1_ > DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis1_ = DRIFT_MAX_TRIM_DPS;
                                    else if (drift_trim_axis1_ < -DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis1_ = -DRIFT_MAX_TRIM_DPS;
                                    if (drift_trim_axis2_ > DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis2_ = DRIFT_MAX_TRIM_DPS;
                                    else if (drift_trim_axis2_ < -DRIFT_MAX_TRIM_DPS)
                                        drift_trim_axis2_ = -DRIFT_MAX_TRIM_DPS;

                                    if (++drift_diag_counter_ % 10 == 0) {
                                        MOUNT_LOG_INFO("Drift correction (ALT_AZ/CASUAL): err1={:.4f}° err2={:.4f}° "
                                                       "trim1={:.4f}°/s trim2={:.4f}°/s",
                                                       err1, err2, drift_trim_axis1_, drift_trim_axis2_);
                                    }
                                }
                            }
                        }

                        const double cmd_rate_1 = smoothed_rate_1 + drift_trim_axis1_;
                        const double cmd_rate_2 = smoothed_rate_2 + drift_trim_axis2_;

                        // Use a meaningful threshold (1e-6 deg/s servo) instead of 1e-12
                        // to reduce CAN bus traffic while still catching real changes.
                        const double RATE_CHANGE_THRESHOLD = 1e-6;
                        // Detect first iteration (last_sent_rate_* are NaN initially)
                        // or rate change beyond threshold.  Without the isfinite()
                        // guard, NaN-NaN=NaN causes rate_changed to stay false forever.
                        bool rate_changed = first_iteration ||
                                           (std::abs(cmd_rate_1 - last_sent_rate_1_) > RATE_CHANGE_THRESHOLD) ||
                                           (std::abs(cmd_rate_2 - last_sent_rate_2_) > RATE_CHANGE_THRESHOLD);
                        if (rate_changed) {
                            if (config_.tracking_config.split_tracking_loop) {
                                publishVelocityCommand(cmd_rate_1, cmd_rate_2, snap_tracking_accel);
                                last_sent_rate_1_ = cmd_rate_1;
                                last_sent_rate_2_ = cmd_rate_2;
                            } else {
                                try {
                                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                                        hal_axis1_motor_->setVelocity(cmd_rate_1, snap_tracking_accel);
                                        hal_axis2_motor_->setVelocity(cmd_rate_2, snap_tracking_accel);
                                    }
                                    last_sent_rate_1_ = cmd_rate_1;
                                    last_sent_rate_2_ = cmd_rate_2;
                                } catch (const std::exception& e) {
                                    MOUNT_LOG_WARN("HAL motor control error during tracking: {}", e.what());
                                }
                            }
                        }
                    }
                }
                
                // Fire callbacks for mid-iteration state transitions
                if (meridian_flip_triggered_) {
                    notifyStatusChanged();  // TRACKING → MERIDIAN_FLIP
                }
                if (flip_completed_) {
                    notifyStatusChanged();  // MERIDIAN_FLIP → TRACKING
                }
            }
            
            // Capture state after tracking-loop exit for callback invocation outside lock.
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                exit_state = state_;
                exit_error = error_message_;
            }

            // ignore_errors: log the event, reset the drive faults and resume
            // tracking in place.  The mount must NOT transition to IDLE for an
            // error that happened while tracking was active.
            //
            // Exception — deterministic physical limits: a soft/cable-wrap limit is
            // a property of the axis POSITION, not a latched drive fault.
            // resetHalFaults() cannot move the axis, so every retry re-faults on
            // the very next iteration (observed: 3 identical attempts within 3 s
            // on 2026-12-13 20:56:56–59, then a latched ERROR that clients showed
            // as an "IDLE" mount).  Latch ERROR on the first occurrence instead and
            // let the operator unwind/flip/re-home before resuming.
            const bool physical_limit_error =
                exit_error.find("Soft limit reached") != std::string::npos;
            if (exit_state == MountStatus::State::ERROR &&
                !physical_limit_error &&
                config_.mount_config.ignore_errors &&
                tracking_active_ &&
                ignored_error_count < max_ignored_errors) {
                ++ignored_error_count;
                MOUNT_LOG_WARN("Controller error ignored (ignore_errors=true, "
                               "attempt {}/{}): '{}' — clearing drive errors and "
                               "resuming tracking",
                               ignored_error_count, max_ignored_errors, exit_error);
                // Halt the drives first (the loop may have exited with a
                // velocity command latched), then clear the CiA 402 faults and
                // re-enable both motors.
                publishStop();
                if (hal_axis1_motor_) hal_axis1_motor_->stop();
                if (hal_axis2_motor_) hal_axis2_motor_->stop();
                resetHalFaults();
                // Reset the transient detection state that tripped the guard so
                // the resumed session starts from a clean slate.
                dec_desync_count_ = 0;
                large_residual_count_ = 0;
                last_dec_residual_ = std::numeric_limits<double>::quiet_NaN();
                last_large_residual_ = std::numeric_limits<double>::quiet_NaN();
                stall_check_initialized_ = false;
                catchup_active_axis1_ = false;
                catchup_active_axis2_ = false;
                last_sent_rate_1_ = std::numeric_limits<double>::quiet_NaN();
                last_sent_rate_2_ = std::numeric_limits<double>::quiet_NaN();
                // Re-seed the integrator from the physical drive BEFORE resuming:
                // a NaN position left by the guard would otherwise re-trigger it
                // immediately. refreshPositionsFromHAL() is not used here because
                // it deliberately skips untrusted incremental drive counters.
                double seed1 = std::numeric_limits<double>::quiet_NaN();
                double seed2 = std::numeric_limits<double>::quiet_NaN();
                try {
                    if (hal_axis1_motor_) {
                        seed1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                    }
                    if (hal_axis2_motor_) {
                        seed2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("ignore_errors recovery: drive position read failed: {}",
                                   e.what());
                }
                {
                    std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                    if (std::isfinite(seed1)) {
                        raw_servo_axis1_position_ = seed1;
                        axis1_position_ = seed1 + home_offset_axis1_;
                    }
                    if (std::isfinite(seed2)) {
                        raw_servo_axis2_position_ = seed2;
                        axis2_position_ = seed2 + home_offset_axis2_;
                    }
                    // Never resume with a non-finite integrator or controller state.
                    if (!std::isfinite(axis1_position_)) axis1_position_ = 0.0;
                    if (!std::isfinite(axis2_position_)) axis2_position_ = 0.0;
                    axis1_rate_ = 0.0;
                    axis2_rate_ = 0.0;
                    guider_pos_offset_axis1_ = 0.0;
                    guider_pos_offset_axis2_ = 0.0;
                    guide_rate_axis1_ = 0.0;
                    guide_rate_axis2_ = 0.0;
                    guide_remaining_s_axis1_ = 0.0;
                    guide_remaining_s_axis2_ = 0.0;
                    drift_trim_axis1_ = 0.0;
                    drift_trim_axis2_ = 0.0;
                    drift_correction_initialized_ = false;
                    accumulated_correction_axis1_ = 0.0;
                    accumulated_correction_axis2_ = 0.0;
                    smoothed_rate_factor_ = 1.0;
                    rate_factor_primed_ = false;
                    state_ = MountStatus::State::TRACKING;
                    error_message_.clear();
                }
                // Drop any NaN/Inf state captured by the position Kalman filter
                // (a numerical glitch would otherwise immediately re-trigger the
                // same guard on the resumed session).
                if (position_kf_ && position_kf_->initialized) {
                    position_kf_->init(axis1_position_, axis2_position_,
                                       config_.mount_config.process_noise,
                                       config_.mount_config.measurement_noise);
                }
                notifyStatusChanged();  // stays TRACKING — never IDLE
                continue;
            }

            if (exit_state == MountStatus::State::ERROR) {
                // Stop motors immediately on error. The tracking loop may have exited
                // due to a soft-limit violation, NaN/Inf detection, or HAL safety error
                // while CANopen drives were in Profile Velocity mode. Without an explicit
                // stop, the motors continue running at the last commanded velocity
                // indefinitely, causing uncontrolled mount rotation.
                // Publish the latched stop first so the io writer thread also halts
                // and never re-emits the stale velocity command afterwards.
                publishStop();
                if (hal_axis1_motor_) hal_axis1_motor_->stop();
                if (hal_axis2_motor_) hal_axis2_motor_->stop();
                notifyError(exit_error);
                notifyStatusChanged();
            } else if (exit_state == MountStatus::State::MERIDIAN_FLIP) {
                // TRACKING → MERIDIAN_FLIP (triggered by auto-detection in the loop)
                notifyStatusChanged();
            } else if (exit_state == MountStatus::State::TRACKING) {
                // MERIDIAN_FLIP → TRACKING (flip completed successfully)
                notifyStatusChanged();
            } else if (exit_state == MountStatus::State::IDLE) {
                // Tracking stopped externally via stop() — or the loop stopped
                // itself (P0-3 no-flip winding protection).  In the self-stop case
                // stop() was not called, so the latched velocity command / running
                // drives must be halted here.
                if (tracking_active_) {
                    tracking_active_ = false;
                    publishStop();
                    if (hal_axis1_motor_) hal_axis1_motor_->stop();
                    if (hal_axis2_motor_) hal_axis2_motor_->stop();
                }
                notifyStatusChanged();
            }

            // Normal exit — leave the ignore_errors retry loop.
            break;
            }  // end for (;;) ignore_errors retry loop

            // The calc loop is the producer for the io threads.  Once it exits,
            // signal them to terminate so they do not linger until the next join;
            // the io writer honours a latched stop_motors before observing this.
            tracking_active_ = false;
            io_active_ = false;

            // ── Auto-restart after a recoverable tracking error ─────────────
            // Full recovery policy:
            //   * numerical glitches (NaN/Inf) are always recoverable,
            //   * a single watchdog stall is recoverable only when explicitly
            //     enabled (tracking_auto_restart_include_watchdog),
            //   * safety errors (soft-limit, desync, HAL) are NEVER retried —
            //     they indicate a physical/hardware condition that must be
            //     resolved by the operator.
            const bool numerical_error =
                exit_error.find("Numerical error") != std::string::npos;
            const bool watchdog_error =
                exit_error.find("watchdog") != std::string::npos;
            const bool recoverable =
                numerical_error ||
                (watchdog_error &&
                 config_.tracking_config.tracking_auto_restart_include_watchdog);
            if (exit_state == MountStatus::State::ERROR &&
                recoverable &&
                config_.tracking_config.tracking_auto_restart &&
                tracking_auto_restart_count_ < config_.tracking_config.tracking_auto_restart_attempts) {
                ++tracking_auto_restart_count_;
                const double restart_ra = tracking_target_ra_hours_;
                const double restart_dec = tracking_target_dec_deg_;
                MOUNT_LOG_WARN("Tracking auto-restart ({}/{}) after recoverable error",
                               tracking_auto_restart_count_,
                               config_.tracking_config.tracking_auto_restart_attempts);
                // Hand the restart to the controller-owned supervisor thread.
                // It is joined in shutdown()/~Impl(), so it can never outlive
                // the object, and Stop/slew/park bump the generation so a
                // queued restart is discarded.
                scheduleAutoRestart(restart_ra, restart_dec, mode,
                                    customRateRaArcsecPerSec,
                                    customRateDecArcsecPerSec);
            }
        });
        }  // end thread_mutex_ scope
        
        return true;
    }
    
    void stop() {
        // Invalidate any pending/frozen auto-restart and wait for an in-flight
        // supervisor startTracking() to finish before stopping the work thread.
        // This makes Stop authoritative: a deferred restart can never resurrect
        // tracking after the operator pressed Stop.
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        tracking_active_ = false;
        io_active_ = false;
        
        // Signal any running work thread (slew / tracking / park / flip) to
        // stop by transitioning to IDLE BEFORE joining.  The slew and park
        // monitoring threads exit when state_ != SLEWING / state_ != PARKING;
        // setting IDLE here lets them terminate promptly instead of blocking
        // joinWorkThread() until the move completes (or the watchdog fires).
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            if (state_ == MountStatus::State::SLEWING ||
                state_ == MountStatus::State::TRACKING ||
                state_ == MountStatus::State::MERIDIAN_FLIP ||
                state_ == MountStatus::State::PARKING) {
                state_ = MountStatus::State::IDLE;
            } else if (state_ == MountStatus::State::ERROR) {
                // A soft-limit violation / watchdog / safety fault during
                // tracking or slewing leaves the controller in ERROR.  The Web
                // UI "Stop" button is the operator's universal "halt and make
                // the mount usable again" action, so recover ERROR → IDLE here
                // too.  Without this, the controller stayed stuck in ERROR and
                // slewToEquatorial()/startTracking() rejected every subsequent
                // move ("no further movement possible after Stop" symptom),
                // forcing the operator to find the separate Clear Errors
                // button.
                state_ = MountStatus::State::IDLE;
                error_message_.clear();
                meridian_flip_pending_ = false;
                meridian_flip_in_progress_ = false;
                flip_soft_limit_cooldown_ = 0;
                // Reset the soft-limit evaluation state so the next movement
                // does not inherit stale "hard limit exceeded" flags from the
                // position that triggered the error.
                soft_limit_warning_active_ = false;
                soft_limit_deceleration_active_ = false;
                soft_limit_distance_axis1_ = 0.0;
                soft_limit_distance_axis2_ = 0.0;
                soft_limit_warning_message_.clear();
            }
        }
        
        joinWorkThread();
        
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            
            // Zero rates under rate_mutex_ — applyGuiderCorrection() may be running
            // concurrently on the guider callback thread and modifying rates.
            {
                std::lock_guard<std::shared_mutex> rate_lock(*rate_mutex_);
                axis1_rate_ = 0.0;
                axis2_rate_ = 0.0;
            }
            
            // Clear velocity/position-control flags so refreshPositionsFromHAL
            // does not overwrite zeroed rates with stale 0x606C data.
            axis_velocity_control_active_[0] = false;
            axis_velocity_control_active_[1] = false;
            axis_position_control_active_[0] = false;
            axis_position_control_active_[1] = false;
            
            // Zero the actual motor velocity cache so the UI shows 0 °/s
            // immediately after Stop (the CANopen 0x606C object may still
            // report stale non-zero velocity).
            actual_axis1_rate_ = 0.0;
            actual_axis2_rate_ = 0.0;
            
            // NOTE: hal_interface_->stop() is intentionally NOT called here.
            // Stopping the HAL would halt all CAN bus communication, preventing
            // refreshPositionsFromHAL() from reading motor positions. The UI
            // needs live position updates even when the mount is idle.
            // The HAL is only stopped during shutdown().
        }  // state_mutex_ released here
        
        // Stop HAL motors OUTSIDE state_mutex_ — motor stop is blocking CAN I/O
        // and can hold the interface for the response timeout on an unresponsive
        // drive.  Holding state_mutex_ across it would stall getStatus() and
        // every other gRPC call (the original INDI-freeze symptom).
        if (hal_axis1_motor_) hal_axis1_motor_->stop();
        if (hal_axis2_motor_) hal_axis2_motor_->stop();
        
        // Notify status callback outside state_mutex_ lock
        notifyStatusChanged();  // any moving state → IDLE
    }
    
    void park() {
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        // Lock thread_mutex_ across join + state-check + create to prevent data race.
        // joinWorkThread() is called WITHOUT holding state_mutex_ to avoid deadlock
        // with a running work thread that may hold state_mutex_.
        {
            std::lock_guard<std::shared_mutex> tlock(*thread_mutex_);
            
            // Signal any running work thread (e.g. tracking loop) to stop before joining.
            // See slewToEquatorial() for detailed explanation.
            tracking_active_ = false;
            
            // Join any previous work thread first
            joinWorkThreadLocked();
            
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                
                if (state_ == MountStatus::State::PARKED) return;
                if (state_ == MountStatus::State::PARKING) return;
                
                // Clear any errors before starting park sequence
                if (hal_safety_monitor_) {
                    hal_safety_monitor_->clearErrors(0);
                    hal_safety_monitor_->clearErrors(1);
                }
                
                state_ = MountStatus::State::PARKING;
                
                // Stop any active motion via HAL first
                if (hal_axis1_motor_) hal_axis1_motor_->stop();
                if (hal_axis2_motor_) hal_axis2_motor_->stop();
                
                // Park targets – move to configurable park position.
                // Park positions are configured in telescope/mount degrees;
                // convert to RAW servo degrees: raw = telescope*gear - home_offset.
                // Without the home_offset subtraction the drive parks at a wrong
                // absolute position (offset by the homing reference).
                const double ha_gear = config_.mount_config.ha_axis_params.gear_ratio;
                const double dec_gear = config_.mount_config.dec_axis_params.gear_ratio;
                axis1_target_ = config_.safety_config.park_position_axis1 * ha_gear - home_offset_axis1_;
                axis2_target_ = config_.safety_config.park_position_axis2 * dec_gear - home_offset_axis2_;
                tracking_active_ = false;
            }
            
            notifyStatusChanged();  // any → PARKING
            
            work_thread_ = std::thread([this]() {
            const double PARK_VELOCITY = 2.0;      // deg/s
            const double PARK_ACCELERATION = 1.0;  // deg/s²
            const int POLL_MS = 100;
            const double POSITION_TOLERANCE_DEG = 0.5;
            const int PARK_TIMEOUT_MS = 30000;     // 30s max parking time
            int elapsed_ms = 0;
            bool motion_started = false;
            
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                // Re-enable HAL motors, then set position targets
                hal_axis1_motor_->enable();
                hal_axis2_motor_->enable();
                
                motion_started = hal_axis1_motor_->setPosition(axis1_target_, PARK_VELOCITY, PARK_ACCELERATION);
                motion_started = hal_axis2_motor_->setPosition(axis2_target_, PARK_VELOCITY, PARK_ACCELERATION) && motion_started;
            } else {
                motion_started = true;
            }
            
            if (!motion_started) {
                MOUNT_LOG_ERROR("Park motion failed to start");
                {
                    std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                    state_ = MountStatus::State::IDLE;
                }
                notifyStatusChanged();  // PARKING → IDLE (motion failure)
                return;
            }
            
            while (elapsed_ms < PARK_TIMEOUT_MS) {
                // Check if parking was cancelled
                {
                    std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                    if (state_ != MountStatus::State::PARKING) break;
                }
                
                bool reached = true;
                
                if (hal_axis1_motor_ && hal_axis2_motor_) {
                    // HAL path: poll MotorControl::targetReached() during park
                    try {
                        reached = hal_axis1_motor_->targetReached() && hal_axis2_motor_->targetReached();
                        
                        // Update internal positions from HAL encoder feedback for accuracy
                        if (reached && hal_axis1_encoder_ && hal_axis2_encoder_) {
                            auto enc1 = hal_axis1_encoder_->read();
                            auto enc2 = hal_axis2_encoder_->read();
                            if (enc1.data_valid && enc2.data_valid) {
                                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                                axis1_position_ = enc1.position_deg;
                                axis2_position_ = enc2.position_deg;
                                // Keep raw servo positions in sync so getStatus()
                                // reports consistent telescope positions.
                                raw_servo_axis1_position_ = enc1.position_deg;
                                raw_servo_axis2_position_ = enc2.position_deg;
                            }
                        }
                    } catch (const std::exception& e) {
                        MOUNT_LOG_WARN("HAL motor error during park: {}", e.what());
                        reached = false;
                    }
                } else {
                    // Simulation path: gradually move axes towards park position.
                    // Note: axis positions here are in telescope degrees (no hardware),
                    // and raw_servo positions track the same value for getStatus().
                    std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                    double d1 = config_.safety_config.park_position_axis1 - axis1_position_;
                    double d2 = config_.safety_config.park_position_axis2 - axis2_position_;
                    double step = 2.0;
                    
                    if (std::abs(d1) > POSITION_TOLERANCE_DEG) {
                        axis1_position_ += std::copysign(std::min(step, std::abs(d1)), d1);
                        reached = false;
                    } else {
                        axis1_position_ = config_.safety_config.park_position_axis1;
                    }
                    
                    if (std::abs(d2) > POSITION_TOLERANCE_DEG) {
                        axis2_position_ += std::copysign(std::min(step, std::abs(d2)), d2);
                        reached = false;
                    } else {
                        axis2_position_ = config_.safety_config.park_position_axis2;
                    }
                    
                    // Keep raw_servo positions in sync so getStatus() reports
                    // correct telescope positions (raw_servo / gear_ratio).
                    // Without this, telescope_axis1/2_position stays at 0.0
                    // after parking completes in simulation mode.
                    raw_servo_axis1_position_ = axis1_position_;
                    raw_servo_axis2_position_ = axis2_position_;
                }
                
                if (reached) {
                    std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                    axis1_rate_ = 0.0;
                    axis2_rate_ = 0.0;
                    state_ = MountStatus::State::PARKED;
                    
                    // Disable motors for power saving and safety when parked
                    if (hal_axis1_motor_) hal_axis1_motor_->disable();
                    if (hal_axis2_motor_) hal_axis2_motor_->disable();
                    
                    MOUNT_LOG_INFO("Mount parked successfully at ({}, {})", config_.safety_config.park_position_axis1, config_.safety_config.park_position_axis2);
                    break;
                }
                
                std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));
                elapsed_ms += POLL_MS;
            }
            
            // Timeout: if parking didn't complete, log and revert to safe state
            if (elapsed_ms >= PARK_TIMEOUT_MS) {
                MOUNT_LOG_ERROR("Park timeout after {}ms", PARK_TIMEOUT_MS);
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                if (state_ == MountStatus::State::PARKING) {
                    state_ = MountStatus::State::IDLE;
                }
            }
            // Capture state after park loop for callback invocation outside lock.
            MountStatus::State exit_state;
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                exit_state = state_;
            }
            if (exit_state == MountStatus::State::PARKED) {
                notifyStatusChanged();  // PARKING → PARKED
            } else if (exit_state == MountStatus::State::IDLE) {
                notifyStatusChanged();  // PARKING → IDLE (timeout or cancelled)
            }
        });
        }  // end thread_mutex_ scope
    }
    
    void unpark() {
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            if (state_ == MountStatus::State::PARKED) {
                state_ = MountStatus::State::IDLE;
            }
        }  // state_mutex_ released
        notifyStatusChanged();  // PARKED → IDLE
    }

    // Reset drive-level faults (CiA 402) and re-enable both motors.  Does NOT
    // change the controller state: it is shared by clearErrors() (which then
    // transitions ERROR → IDLE) and by the ignore_errors recovery path (which
    // must stay in TRACKING).
    void resetHalFaults() {
        if (hal_safety_monitor_) {
            try {
                hal_safety_monitor_->clearErrors(0);
                hal_safety_monitor_->clearErrors(1);
            } catch (const std::exception& e) {
                MOUNT_LOG_WARN("HAL clearErrors exception: {}", e.what());
            }
        }
        if (hal_axis1_motor_) {
            try {
                hal_axis1_motor_->clearErrors();
                // Re-enable the motor that may have been disabled by a failed
                // command.  Without this, the motor stays permanently disabled
                // after a single SDO timeout and the mount cannot move.
                hal_axis1_motor_->enable();
            } catch (const std::exception& e) {
                MOUNT_LOG_WARN("HAL axis 0 clearErrors exception: {}", e.what());
            }
        }
        if (hal_axis2_motor_) {
            try {
                hal_axis2_motor_->clearErrors();
                hal_axis2_motor_->enable();
            } catch (const std::exception& e) {
                MOUNT_LOG_WARN("HAL axis 1 clearErrors exception: {}", e.what());
            }
        }
    }

    void clearErrors() {
        // Join any background thread first — it may be in an ERROR loop
        joinWorkThread();
        
        // ── Reset HAL errors on both axes ALWAYS ─────────────────────
        // Drive-level faults (CiA 402 fault state) can occur even when
        // the controller state_ is not ERROR (e.g. IDLE after a quick
        // stop).  The fault reset and motor re-enable must run
        // unconditionally so the user can recover from hardware faults
        // regardless of the logical controller state.
        resetHalFaults();

        // ── Reset controller state if in ERROR ──────────────────────
        bool was_error = false;
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            
            if (state_ == MountStatus::State::ERROR) {
                // Reset tracking flags to safe defaults
                tracking_active_ = false;
                meridian_flip_pending_ = false;
                meridian_flip_in_progress_ = false;
                flip_soft_limit_cooldown_ = 0;
                
                // Clear error state
                state_ = MountStatus::State::IDLE;
                error_message_.clear();
                was_error = true;
                
                MOUNT_LOG_INFO("Mount error state cleared, returned to IDLE");
            } else {
                MOUNT_LOG_INFO("HAL errors cleared (controller was not in ERROR state)");
            }
        }
        
        // Notify outside the lock — notifyStatusChanged() internally acquires
        // state_mutex_ (shared), and calling it while holding state_mutex_
        // (exclusive) causes std::resource_deadlock_would_occur.
        if (was_error) {
            notifyStatusChanged();  // ERROR → IDLE
        }
    }
    
    MountStatus getStatus() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        MountStatus status;
        status.state = state_;
        // axis1/axis2_position are assigned below from raw_servo1/raw_servo2
        // (the physical ground-truth), NOT from the internal tracking state —
        // single source of truth for the reported servo position.
        // Telescope position: servo degrees divided by gear ratio gives
        // the actual telescope axis position on the sky.
        // Uses raw_servo_axis1_position_ (updated by refreshPositionsFromHAL
        // from the physical drive) as the ground-truth position.  During
        // tracking, axis1_position_ is managed exclusively by the tracking
        // loop and may diverge from the drive if the drive lags; the raw
        // servo position always reflects what the hardware reports.
        // Guard against zero or near-zero gear_ratio (e.g. from corrupted config)
        // that would produce inf/nan in the status display and logs.
        double ha_gear = config_.mount_config.ha_axis_params.gear_ratio;
        double dec_gear = config_.mount_config.dec_axis_params.gear_ratio;
        if (ha_gear < 1.0) ha_gear = 360.0;
        if (dec_gear < 1.0) dec_gear = 360.0;

        // Compute raw telescope positions from CANopen ground-truth (servo / gear_ratio).
        // For incremental encoders at startup, the HAL reports 0.0 until the mount
        // moves.  Fall back to the internally tracked axis positions (initialised
        // from park config) when the raw servo position is zero but the internal
        // position is non-zero.
        double raw_servo1 = raw_servo_axis1_position_;
        double raw_servo2 = raw_servo_axis2_position_;
        // For authoritative HALs (MF7025V2/SIMULATED) zero is the true
        // physical position — do not replace it with the park-initialised
        // internal position.  For incremental encoders zero means "unknown",
        // so fall back to the internally tracked (park) position.
        if (!halPositionIsAuthoritative()) {
            if (std::abs(raw_servo1) < 0.001 && std::abs(axis1_position_) > 0.001)
                raw_servo1 = axis1_position_;
            if (std::abs(raw_servo2) < 0.001 && std::abs(axis2_position_) > 0.001)
                raw_servo2 = axis2_position_;
        }

        // Report the physical servo position (single source of truth).  The
        // internal axis1/axis2_position_ remains the tracking-loop working
        // state and is no longer exposed directly through getStatus().
        status.axis1_position = raw_servo1;
        status.axis2_position = raw_servo2;

        double raw_tel_axis1 = raw_servo1 / ha_gear;
        double raw_tel_axis2 = raw_servo2 / dec_gear;
        // Preserve the raw telescope positions for the on-sky computation
        // below.  The display normalization (next block) folds the Dec-like axis
        // for EQUATORIAL_LIKE CASUAL; reusing those folded values in
        // mountOrientationToEquatorial would mirror the direction (folding Dec
        // without a matching 180° HA shift is not a pure rotation).
        const double on_sky_axis1 = raw_tel_axis1;
        const double on_sky_axis2 = raw_tel_axis2;
        MOUNT_LOG_DEBUG("getStatus telescope: raw_servo1={:.2f} raw_servo2={:.2f} ha_gear={:.1f} dec_gear={:.1f} → tel1={:.4f}° tel2={:.4f}°",
            raw_servo1, raw_servo2, ha_gear, dec_gear, raw_tel_axis1, raw_tel_axis2);

        // Normalize telescope positions to [0°, 360°) for consistent display.
        // -50° → 310°, 400° → 40°, etc.
        if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
            // HA in [0°, 360°)
            raw_tel_axis1 = std::fmod(raw_tel_axis1, 360.0);
            if (raw_tel_axis1 < 0.0) raw_tel_axis1 += 360.0;
            // Dec: keep in [-90°, 90°] astronomical range; flip back if needed
            if (raw_tel_axis2 > 90.0) raw_tel_axis2 = 180.0 - raw_tel_axis2;
            if (raw_tel_axis2 < -90.0) raw_tel_axis2 = -180.0 - raw_tel_axis2;
            // Normalize Dec to [0°, 360°) as well
            raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
            if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
        } else if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
            // Altitude in [0°, 90°], Azimuth in [0°, 360°)
            if (raw_tel_axis1 > 90.0) raw_tel_axis1 = 90.0;
            if (raw_tel_axis1 < 0.0) raw_tel_axis1 = 0.0;
            raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
            if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
        } else {  // CASUAL
            if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                // axis1 = hour-angle-like (θ2 = atan2) → normalize to [0°, 360°)
                // exactly like the EQUATORIAL branch. axis2 = declination-like
                // (θ1 = asin) → fold to [-90°, 90°]. Clamping the HA-like axis to a
                // ±90° window corrupts it, which breaks the bootstrap quaternion fit
                // and the on-sky position reported to INDI.
                raw_tel_axis1 = std::fmod(raw_tel_axis1, 360.0);
                if (raw_tel_axis1 < 0.0) raw_tel_axis1 += 360.0;
                if (raw_tel_axis2 > 90.0) raw_tel_axis2 = 180.0 - raw_tel_axis2;
                if (raw_tel_axis2 < -90.0) raw_tel_axis2 = -180.0 - raw_tel_axis2;
                raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
                if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
            } else {
                // axis1 = altitude-like (θ1 = asin) → spans [-90°, 90°]; axis2 is
                // azimuth-like (θ2 = atan2) → normalize to [0°, 360°).
                if (raw_tel_axis1 > 90.0) raw_tel_axis1 = 90.0;
                if (raw_tel_axis1 < -90.0) raw_tel_axis1 = -90.0;
                raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
                if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
            }
        }

        status.telescope_axis1_position = raw_tel_axis1;
        status.telescope_axis2_position = raw_tel_axis2;
        // Read rates under rate_mutex_ — applyGuiderCorrection() writes them
        // concurrently on the guider callback thread.
        {
            std::shared_lock<std::shared_mutex> rate_lock(*rate_mutex_);
            status.axis1_rate = axis1_rate_;
            status.axis2_rate = axis2_rate_;
        }
        // Report actual CANopen motor velocities (from refreshPositions).
        // These reflect what the drive is physically doing, as opposed to
        // axis1_rate_/axis2_rate_ which hold the commanded tracking rates.
        status.actual_axis1_rate = actual_axis1_rate_;
        status.actual_axis2_rate = actual_axis2_rate_;
        status.axis1_target = axis1_target_;
        status.axis2_target = axis2_target_;
        status.encoders_active = encoders_active_;
        status.guider_active = guider_active_;
        status.tpoint_calibrated = tpoint_calibrated_;
        // tracking_error_ra/dec are computed below from the corrected on-sky
        // position once ra_hours/dec_deg are available.  They used to be copied
        // from members that were never updated, so the CSV log always contained
        // 0.000.
        status.timestamp = std::chrono::system_clock::now();
        // error_message is populated by setErrorCallback or error handlers
        // It's stored separately and attached to the status here
        status.error_message = error_message_;
        // Keep the state-transition / error history up to date even when no
        // explicit notifyStatusChanged() fires (the main loop polls getStatus()
        // every ~100 ms).
        recordStateHistory(state_, error_message_);
        
        // Meridian flip status
        status.meridian_flip_pending = meridian_flip_pending_;
        status.meridian_flip_in_progress = meridian_flip_in_progress_;
        status.pier_side = pier_side_;
        status.time_to_meridian = time_to_meridian_;

        // Axis1 winding budget: the unwrapped, home-referenced HA coordinate is
        // exactly what the ±soft_limit_axis1 stop protects.  Exposed so clients
        // (Web UI / INDI / API) can warn long before the deceleration zone.
        {
            const double ha_gear_stat = haGear();
            const double winding = (ha_gear_stat > 0.0) ? axis1_position_ / ha_gear_stat : 0.0;
            status.axis1_winding_degrees = winding;
            status.axis1_winding_margin_degrees =
                config_.safety_config.soft_limits_enabled
                    ? std::min(config_.safety_config.soft_limit_axis1_max - winding,
                               winding - config_.safety_config.soft_limit_axis1_min)
                    : std::numeric_limits<double>::infinity();
        }
        // Countdown to a pending flip slew — the imaging pause the operator must
        // honour even before the mount leaves TRACKING.
        status.meridian_flip_delay_remaining = 0.0;
        if (meridian_flip_pending_ && !meridian_flip_in_progress_) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - meridian_flip_pending_time_).count();
            const double delay_s = config_.safety_config.meridian_flip_delay_minutes * 60.0;
            status.meridian_flip_delay_remaining =
                std::max(0.0, delay_s - static_cast<double>(elapsed));
        }
        
        // Soft safety limits status
        status.soft_limit_warning_active = soft_limit_warning_active_;
        status.soft_limit_deceleration_active = soft_limit_deceleration_active_;
        status.soft_limit_distance_axis1 = soft_limit_distance_axis1_;
        status.soft_limit_distance_axis2 = soft_limit_distance_axis2_;
        status.soft_limit_warning_message = soft_limit_warning_message_;

        // Bootstrap / encoder status fields (plan §8.4)
        status.encoders_absolute = config_.mount_config.encoders_absolute;
        status.bootstrap_mode = static_cast<int>(bootstrap_mode_);
        status.bootstrap_calibrated = bootstrap_calibrated_;
        status.bootstrap_measurement_count = static_cast<int>(bootstrap_measurements_.size());
        status.auto_bootstrap_active = isAutoBootstrapActive();

        // Environmental conditions — read under env_mutex_ (level 1 below state_mutex_)
        {
            std::shared_lock<std::shared_mutex> env_lock(*env_mutex_);
            status.env_temperature = env_temperature_;
            status.env_pressure = env_pressure_;
            status.env_humidity = env_humidity_;
        }

        // Tracking target info
        status.tracking_active = (state_ == MountStatus::State::TRACKING);
        // tracking_target_ra_hours_ is stored in the RAW HA frame (so the
        // tracking loop can compute HA = LST - RA without a post-flip 180°
        // swing).  Report the on-sky target, matching current_ra below.
        {
            double target_ra_sky = tracking_target_ra_hours_;
            if (meridian_flipped_) target_ra_sky += 12.0;
            target_ra_sky = std::fmod(target_ra_sky, 24.0);
            if (target_ra_sky < 0.0) target_ra_sky += 24.0;
            status.tracking_target_ra = target_ra_sky;
        }
        status.tracking_target_dec = tracking_target_dec_deg_;

        // Tracking telemetry / diagnostics — read under state_mutex_.
        status.rate_factor = smoothed_rate_factor_;
        status.correction_accumulated_axis1 = accumulated_correction_axis1_;
        status.correction_accumulated_axis2 = accumulated_correction_axis2_;
        status.drift_trim_axis1 = drift_trim_axis1_;
        status.drift_trim_axis2 = drift_trim_axis2_;
        status.guide_offset_axis1 = guider_pos_offset_axis1_;
        status.guide_offset_axis2 = guider_pos_offset_axis2_;

        // Home / frame telemetry (P0.1 / P2.8) — exposes the frame consistency
        // state to INDI so KStars can show "not homed" instead of a stale sky
        // position after a restart with incremental encoders.
        status.homed = homed_;
        status.home_required = motionRequiresHome();
        status.home_offset_axis1 = home_offset_axis1_;
        status.home_offset_axis2 = home_offset_axis2_;
        status.rewind_last_axis1 = last_rewind_axis1_;
        status.rewind_last_axis2 = last_rewind_axis2_;

        // Corrected on-sky position — applies the same correction pipeline as
        // the tracking loop (mount orientation quaternion for ALT_AZ/CASUAL and
        // TPOINT fine correction when available). This is the position the mount
        // actually points at, unlike the raw telescope axes reported above.
        {
            const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
            double ra_hours = 0.0, dec_deg = 0.0;
            if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                // axis1 = HA (telescope degrees, normalized to [0°,360°))
                double ha_deg = raw_tel_axis1;
                // After a meridian flip the telescope physically sits 180° away
                // from the astronomical hour angle.  Undo that offset before
                // deriving RA = LST - HA, otherwise the reported RA (and hence
                // the ASCOM RightAscension) jumps 12h after the flip and clients
                // such as PHD2 see a different object.
                if (meridian_flipped_) ha_deg += 180.0;
                ha_deg = std::fmod(ha_deg, 360.0);
                if (ha_deg < 0.0) ha_deg += 360.0;
                if (ha_deg > 180.0) ha_deg -= 360.0;
                const double ha_hours = ha_deg / 15.0;
                const double lst = core::AstronomicalCalculations::calculateLST(
                    jd, config_.mount_config.longitude);
                ra_hours = lst - ha_hours;
                ra_hours = std::fmod(ra_hours, 24.0);
                if (ra_hours < 0.0) ra_hours += 24.0;
                dec_deg = raw_tel_axis2;
                if (dec_deg > 180.0) dec_deg -= 360.0;
            } else {
                // ALT_AZ / CASUAL: reverse the mount orientation quaternion.
                auto eq = astro_calc_->mountOrientationToEquatorial(
                    on_sky_axis1, on_sky_axis2, jd, mount_orientation_.quaternion,
                    config_.mount_config.axis_convention);
                ra_hours = eq.first;
                dec_deg = eq.second;
            }

            if (tpoint_calibrated_ && tpoint_model_) {
                double ha_for_tp = 0.0;
                if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    const double lst = core::AstronomicalCalculations::calculateLST(
                        jd, config_.mount_config.longitude);
                    ha_for_tp = lst - ra_hours;
                    while (ha_for_tp > 12.0) ha_for_tp -= 24.0;
                    while (ha_for_tp < -12.0) ha_for_tp += 24.0;
                }
                auto corrected = tpoint_model_->applyCorrections(
                    ra_hours, dec_deg, ha_for_tp, dec_deg, status.env_temperature);
                ra_hours = corrected.first;
                dec_deg = corrected.second;
            }

            status.current_ra = ra_hours;
            status.current_dec = dec_deg;

            // Tracking error against the commanded target, in arcseconds.
            // RA is reported ON SKY (multiplied by cos(Dec)), matching the
            // methodology used by tools/analysis/analyze_tracking_csv.py.
            if (state_ == MountStatus::State::TRACKING ||
                state_ == MountStatus::State::MERIDIAN_FLIP) {
                // Compare in the SAME (on-sky) frame: ra_hours already
                // includes the meridian_flipped_ 180° offset, while
                // tracking_target_ra_hours_ is the raw-frame HA target.
                double target_ra_sky_err = tracking_target_ra_hours_;
                if (meridian_flipped_) target_ra_sky_err += 12.0;
                double dra_h = std::remainder(ra_hours - target_ra_sky_err,
                                              24.0);
                status.tracking_error_ra =
                    dra_h * 15.0 * 3600.0 *
                    std::cos(tracking_target_dec_deg_ * M_PI / 180.0);
                status.tracking_error_dec =
                    (dec_deg - tracking_target_dec_deg_) * 3600.0;
            }
        }

        return status;
    }

    // Periodically rewind the CANopen drive position counters so they never grow
    // past the ±1,000,000-count window the drives can represent safely.  The
    // config exposes position_rewind_* options but the HAL never acted on them,
    // so the counters grew unbounded across long tracking sessions (the logs
    // showed Dec at ~5,263 turns / ~693M counts) and the drives then ran away on
    // absolute position targets — the "Dec-axis position desync" failure.
    void maybeRewindDriveCounters() {
        if (hal_config_.type != hal::HALType::CANOPEN &&
            hal_config_.type != hal::HALType::MF7025V2) return;
        const auto& cn = config_.hal_config.canopen;
        if (!cn.position_rewind_enabled) return;
        // Before Home the drive counter is not yet the reference for the
        // telescope frame; zeroing it here would shift home_offset against an
        // un-established frame.  home() performs the zero itself.
        if (!drivePositionIsTrusted()) return;

        const auto now = std::chrono::steady_clock::now();
        // P2-9: honour the configured rewind interval instead of the hardcoded
        // 10 s poll (the config option existed but was never read).  A value
        // <= 0 falls back to the old 10 s cadence.
        const double rewind_interval_s =
            (cn.position_rewind_interval_seconds > 0.0)
                ? cn.position_rewind_interval_seconds : 10.0;
        if (std::chrono::duration<double>(now - last_rewind_check_).count() < rewind_interval_s) return;
        last_rewind_check_ = now;

        const double threshold =
            std::clamp(cn.position_rewind_threshold_percent, 1.0, 100.0) / 100.0;
        // Match the STMP42SXI position range configured in servo_init
        // (607Bh:01h/02h = ±2e9).  The drive rejects/clamps absolute targets
        // beyond its range, so keep the counter well inside it.  Rewinding is
        // the only protection against the drive's position counter saturating
        // (607Bh is a 32-bit signed position-actual-value); the ±360° HA
        // winding soft limit means the telescope can spend a full year on one
        // target without rotating the drive beyond a few hundred turns, so an
        // hourly check is ample.
        const double limit_counts = 2000000000.0;

        rewindAxisIfNeeded(0, threshold * limit_counts);
        rewindAxisIfNeeded(1, threshold * limit_counts);
    }

    void rewindAxisIfNeeded(int axis, double max_counts) {
        auto* motor = (axis == 0) ? hal_axis1_motor_.get() : hal_axis2_motor_.get();
        auto* enc = (axis == 0) ? hal_axis1_encoder_.get() : hal_axis2_encoder_.get();
        if (!motor || !enc) return;

        // Rewind only when the mount is IDLE.  The read→zero→verify→shift
        // sequence runs under the EXCLUSIVE state lock so no slew/park/flip/
        // track can start between reading the counter and shifting the frame.
        // Such a race left home_offset/targets offset by however far the drive
        // moved in between, and the next absolute Dec target landed far from the
        // drive ("Dec-axis position desync" runaway).  The common (below
        // threshold) case is checked first WITHOUT the lock so the controller
        // is never blocked by the rewind's SDO reads during normal operation.
        double cpd = 10000.0;
        if (axis < static_cast<int>(config_.hal_config.axes.size())) {
            cpd = config_.hal_config.axes[axis].motor_config.encoder_counts_per_degree;
        }
        if (!(cpd > 0.0)) cpd = 10000.0;

        // Fast path: skip the exclusive lock while the counter is still inside
        // the safe window.
        {
            const auto reading = enc->read();
            if (!reading.data_valid || !std::isfinite(reading.position_deg)) return;
            const double pos = (axis == 0) ? applyAxis1Inversion(reading.position_deg)
                                           : applyAxis2Inversion(reading.position_deg);
            if (std::abs(pos) * cpd < max_counts) return;
        }

        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        if (state_ == MountStatus::State::SLEWING ||
            state_ == MountStatus::State::PARKING ||
            state_ == MountStatus::State::MERIDIAN_FLIP ||
            state_ == MountStatus::State::TRACKING) return;

        // Re-read under the lock: the fast-path read may have raced with motion.
        const auto reading = enc->read();
        if (!reading.data_valid || !std::isfinite(reading.position_deg)) return;
        const double pos_drive = (axis == 0) ? applyAxis1Inversion(reading.position_deg)
                                             : applyAxis2Inversion(reading.position_deg);
        if (std::abs(pos_drive) * cpd < max_counts) return;

        if (!motor->zeroPosition()) {
            const auto fail_now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(fail_now - last_rewind_fail_log_).count() >= 60.0) {
                last_rewind_fail_log_ = fail_now;
                MOUNT_LOG_WARN("Position rewind: zeroPosition failed on axis {} "
                               "(counter {:.1f}°, {:.0f} counts) — the drive VDI 2017h "
                               "'set origin' may not be configured; retrying later",
                               axis, pos_drive, pos_drive * cpd);
            }
            return;
        }

        // Verify the zero actually took effect.  Some drives (STM42M with an
        // unconfigured 2017h VDI) accept the SDO and report success but do NOT
        // reset the counter.  If the counter is still far from zero, shifting
        // home_offset would corrupt the telescope frame — exactly the runaway
        // seen after the first rewind.
        const auto after = enc->read();
        if (!after.data_valid || !std::isfinite(after.position_deg) ||
            std::abs(after.position_deg) > 360.0) {
            const auto fail_now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(fail_now - last_rewind_fail_log_).count() >= 60.0) {
                last_rewind_fail_log_ = fail_now;
                MOUNT_LOG_WARN("Position rewind: axis {} zero did not take effect "
                               "(counter still {:.1f}°) — drive VDI 2017h 'set origin' "
                               "is likely not configured; leaving frame unchanged",
                               axis,
                               after.data_valid ? after.position_deg : pos_drive);
            }
            return;
        }

        // The STM42M "set origin" (2031h:01h) can be TRANSIENT: the counter
        // reads ~0 immediately after the SDO but reverts to its previous value
        // shortly afterwards (the origin is not persisted).  Shifting
        // home_offset on a transient zero double-applies the correction and
        // corrupts the telescope frame — the observed "Dec spins after
        // calibration and the mount loses pointing" failure.  Re-read after a
        // short delay and only shift when the zero actually held.
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const auto after2 = enc->read();
        if (!after2.data_valid || !std::isfinite(after2.position_deg) ||
            std::abs(after2.position_deg) > 360.0) {
            const auto fail_now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(fail_now - last_rewind_fail_log_).count() >= 60.0) {
                last_rewind_fail_log_ = fail_now;
                MOUNT_LOG_WARN("Position rewind: axis {} zero did not persist "
                               "(counter reverted to {:.1f}°) — leaving frame unchanged",
                               axis,
                               after2.data_valid ? after2.position_deg : pos_drive);
            }
            return;
        }

        // The drive counter is now ~0.  Shift the home offset and the active
        // absolute target by the pre-zero value so the reported telescope
        // position and any in-flight target stay exactly where they were.
        if (axis == 0) {
            home_offset_axis1_ += pos_drive;
            axis1_target_ -= pos_drive;
            last_rewind_axis1_ = pos_drive;
        } else {
            home_offset_axis2_ += pos_drive;
            axis2_target_ -= pos_drive;
            last_rewind_axis2_ = pos_drive;
        }
        MOUNT_LOG_INFO("Position rewind: axis {} counter {:.1f}° → 0 "
                       "(home offset adjusted by {:.1f}°)",
                       axis, pos_drive, pos_drive);
    }

    /**
     * @brief Read actual axis positions from CANopen drives and update cached state.
     *
     * Called periodically from the main loop to keep axis1_position_ /
     * axis2_position_ in sync with the physical hardware.  Without this,
     * getStatus() would return stale (0.0) positions unless a slew/track
     * operation was active.
     *
     * Angles are normalized to [0°, 360°) for consistent reporting.
     */
    void refreshPositionsFromHAL() {
        if (!hal_axis1_motor_ || !hal_axis2_motor_) return;

        // Skip position reads if the motors are not enabled.  Each read may
        // time out and block the main loop, making the controller unresponsive
        // and causing instability when gRPC handlers compete for the bus.
        if (!hal_axis1_motor_->isEnabled() && !hal_axis2_motor_->isEnabled())
            return;

        // Keep the drive counters within their safe multi-turn window.
        maybeRewindDriveCounters();

        // ── Read positions OUTSIDE state_mutex_ to prevent timeouts ──
        // Reads can block for up to ~1 s per axis when a motor is
        // unresponsive. Holding state_mutex_ during such reads would make
        // the controller unresponsive to all gRPC calls (getStatus, stop,
        // etc.). Instead, read into local variables first, then take the lock
        // briefly to update the cached state.
        double pos0 = 0.0, pos1 = 0.0, vel0 = 0.0, vel1 = 0.0;
        try {
            pos0 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
            pos1 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
            vel0 = applyAxis1Inversion(hal_axis1_motor_->getActualVelocity());
            vel1 = applyAxis2Inversion(hal_axis2_motor_->getActualVelocity());
        } catch (const std::exception& e) {
            MOUNT_LOG_DEBUG("refreshPositionsFromHAL: {}", e.what());
            return;
        }

        // Only update if the reads returned plausible data.
        if (!std::isfinite(pos0) || !std::isfinite(pos1)) {
            return;
        }

        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);

            // Store raw (absolute) servo motor position from the HAL hardware.
            // This is the ground-truth position; getStatus() reports the
            // telescope position derived from these values regardless of
            // whether tracking is active.
            //
            // Only adopt the drive counter when it is a trusted source for the
            // telescope frame.  Before Home on an incremental-encoder CANopen
            // drive the counter is the persisted absolute multi-turn value
            // (thousands of turns); adopting it here made the first absolute
            // Dec target land ~14 turns from the drive and the mount ran away
            // immediately after power-on.
            if (drivePositionIsTrusted()) {
                raw_servo_axis1_position_ = pos0 + home_offset_axis1_;
                raw_servo_axis2_position_ = pos1 + home_offset_axis2_;
            }
            MOUNT_LOG_DEBUG("refreshPositions: pos0={:.4f} pos1={:.4f} home_off1={:.2f} home_off2={:.2f} → raw1={:.2f} raw2={:.2f}",
                pos0, pos1, home_offset_axis1_, home_offset_axis2_,
                raw_servo_axis1_position_, raw_servo_axis2_position_);

            // During active tracking, the tracking loop OWNS axis1_position_ /
            // axis2_position_.  Overwriting them here with the motor position
            // creates a destructive oscillation: the tracking loop
            // accumulates rate×dt at sidereal rate, then refreshPositions
            // resets the position back to the (lagging) drive value.  In the
            // logs this appears as a repetitive ~20° sawtooth pattern.
            //
            // When tracking is NOT active (IDLE, ERROR, etc.), we still
            // update axis1_position_/axis2_position_ so getStatus() returns
            // the correct drive position for UI display and status queries.
            if (!tracking_active_) {
                // Adopt the physical drive position into the internal working
                // position ONLY when the drive frame is trusted.  Before Home a
                // CANopen drive with incremental-encoder treatment still reports
                // its persisted absolute multi-turn counter (thousands of turns);
                // the old `|| std::abs(axisN_position_) < 0.001` fallback leaked
                // that raw counter into axis1_position_ whenever the internal
                // position happened to be ~0 (the pre-Home park/zero init), and
                // getStatus() then reported the winding as e.g. "10842.6°" until
                // a fresh Home re-anchored the frame.  drivePositionIsTrusted()
                // is already true for the authoritative HALs (MF7025V2, SIMULATED)
                // and after Home, so dropping the fallback loses nothing.
                // Apply home_offset so axis1/2_position_ stays in the
                // offset-adjusted (homed) reference frame.  Without this,
                // getStatus()'s fallback would override the home reference
                // when raw_servo_axis* is near zero (e.g. after Home(0,0)).
                if (drivePositionIsTrusted())
                    axis1_position_ = pos0 + home_offset_axis1_;
                if (drivePositionIsTrusted())
                    axis2_position_ = pos1 + home_offset_axis2_;
            }
            // Store actual motor velocities in dedicated fields.
            // Do NOT overwrite axis1_rate_/axis2_rate_ which hold the
            // commanded tracking rates set by startTracking() — the UI
            // needs both values (commanded vs actual).
            //
            // Always update actual motor velocity from HAL.
            // MF7025v2 reads fresh velocity from 0x9C every cycle
            // and reports 0 when stopped — no stale-data issue.
            actual_axis1_rate_ = vel0;
            actual_axis2_rate_ = vel1;

            // Auto-clear position-control flag when the velocity drops to
            // near-zero, indicating the position profile has completed.
            // We check actual velocity (0x606C) rather than isMoving()
            // because some CANopen drives keep isMoving()=true indefinitely
            // while holding position in "operation enabled" state.  The
            // 0x606C velocity is reliable once the profile finishes — the
            // stale-reading issue documented above only occurs after an
            // explicit stopAxis(), not after normal profile completion.
            if (axis_position_control_active_[0] && std::abs(vel0) < 0.0001) {
                actual_axis1_rate_ = 0.0;
                axis_position_control_active_[0] = false;
            }
            if (axis_position_control_active_[1] && std::abs(vel1) < 0.0001) {
                actual_axis2_rate_ = 0.0;
                axis_position_control_active_[1] = false;
            }

            // Throttled log: servo → telescope position + velocity.
            // Logs every ~50 calls (~5 s at 100 ms main loop) to help
            // diagnose velocity scaling issues.
            refresh_log_counter_++;
            if (refresh_log_counter_ % 50 == 0) {
                double ha_gear_r = config_.mount_config.ha_axis_params.gear_ratio;
                double dec_gear_r = config_.mount_config.dec_axis_params.gear_ratio;
                if (ha_gear_r < 1.0) ha_gear_r = 360.0;
                if (dec_gear_r < 1.0) dec_gear_r = 360.0;
                double telescope_axis1 = pos0 / ha_gear_r;
                double telescope_axis2 = pos1 / dec_gear_r;
                MOUNT_LOG_INFO("HAL pos → Telescope: axis1={:.4f}° axis2={:.4f}° "
                               "| Servo: axis1={:.4f}° axis2={:.4f}° "
                               "| Vel: axis1={:.4f}°/s axis2={:.4f}°/s "
                               "| Gear HA={:.1f}:1 Dec={:.1f}:1",
                               telescope_axis1, telescope_axis2,
                               pos0, pos1, vel0, vel1,
                               config_.mount_config.ha_axis_params.gear_ratio, config_.mount_config.dec_axis_params.gear_ratio);
            }
        }
    }
    
    // After a successful calibration the mount is left IDLE with zero axis
    // velocities.  When auto_track_after_calibration is enabled (config
    // "calibration" section), start tracking the most recently measured catalog
    // target so the object stays centered instead of drifting away.
    // Callers (gRPC RunBootstrapCalibration/RunTPointCalibration, the INDI Sync
    // path and the gamepad buttons) all go through the two run*Calibration()
    // methods below, so implementing this here covers every local control path.
    // Must be called with no locks held.
    void autoTrackAfterCalibration(double ra_hours, double dec_deg) {
        if (!config_.calibration_config.auto_track_after_calibration) {
            return;
        }
        if (!std::isfinite(ra_hours) || !std::isfinite(dec_deg)) {
            MOUNT_LOG_WARN("Auto-track after calibration skipped: invalid target "
                           "RA={:.6f}h Dec={:.4f}°", ra_hours, dec_deg);
            return;
        }
        // Calibration is only allowed while the mount is IDLE, so this is safe.
        MOUNT_LOG_INFO("Auto-track after calibration: RA={:.6f}h Dec={:.4f}°",
                       ra_hours, dec_deg);
        if (!startTracking(ra_hours, dec_deg, config::TrackingMode::SIDEREAL)) {
            MOUNT_LOG_WARN("Auto-track after calibration failed to start tracking "
                           "(RA={:.6f}h Dec={:.4f}°)", ra_hours, dec_deg);
        }
    }

    // Bootstrap calibration API
    bool addBootstrapMeasurement(double observed_ra, double observed_dec,
                                 double expected_ra, double expected_dec,
                                 double mount_ha = 0.0, double mount_dec = 0.0,
                                 bool observed_is_absolute = false) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        // For bootstrap measurements, use default environmental parameters
        double temperature = 15.0;
        double pressure = 1013.25;
        double humidity = 0.5;
        
        // If mount_dec not provided, use expected_dec as approximation
        if (mount_dec == 0.0 && expected_dec != 0.0) {
            mount_dec = expected_dec;
        }
        
        // Store measurement for bootstrap calibration
        bootstrap_measurements_.push_back({
            observed_ra, observed_dec, expected_ra, expected_dec,
            mount_ha, mount_dec, temperature, pressure, humidity,
            0.0, 0.0, 0.0, 2000.0, observed_is_absolute,
            std::chrono::system_clock::now()
        });
        // Keep the proxy auto-bootstrap session lease fresh while measurements
        // are being collected.
        touchAutoBootstrapActivity();
        
        return true;
    }
    
    bool runBootstrapCalibration() {
        {
            std::shared_lock<std::shared_mutex> lock(*state_mutex_);
            if (state_ == MountStatus::State::TRACKING ||
                state_ == MountStatus::State::MERIDIAN_FLIP) {
                MOUNT_LOG_WARN("Bootstrap calibration rejected: mount is tracking or flipping");
                return false;
            }
        }

        if (bootstrap_measurements_.size() < 2) {
            return false;  // Need at least 2 stars for initial alignment
        }
        
        // --- Universal Wahba/SVD for ALL mount types (plan §8.6) ---
        // Previously the code branched on mount_type:
        //   CASUAL      → Wahba/SVD (full 3-DOF rotation)
        //   EQUATORIAL  → mean-offset (simple RA/Dec shift)
        //   ALT_AZ      → mean-offset (simple RA/Dec shift)
        //
        // Now Wahba/SVD is used for EVERY mount type because:
        //   - mount_vec = f(mount_ha, mount_dec) is computed identically
        //     for CASUAL (HA, Dec), EQUATORIAL (HA, Dec), and ALT_AZ (Az, Alt).
        //   - horiz_vec = f(expected_ra, expected_dec) is always the true
        //     horizontal ENU vector at the measurement time/location. The catalog
        //     expected_* is ground truth; observed_* is derived from the current
        //     (not yet calibrated) orientation and would make the fit circular.
        //   - Wahba's problem finds the optimal rotation R: mount_frame → true_horizontal.
        //   - For EQUATORIAL: R absorbs encoder offset as an additional rotation
        //     around the (coincident) mount axes — mathematically exact for any offset.
        //   - For ALT_AZ: R approximates the altitude encoder offset, which is a
        //     translation on the sphere rather than a pure rotation (see caveat below).
        //
        // Algorithm:
        //   1. Convert (expected_ra, expected_dec) at measurement time to true horizontal (alt, az)
        //   2. Convert (mount_ha, mount_dec) to unit vector in mount frame
        //   3. Build cross-covariance matrix B = sum(mount_vec * horiz_vec^T)
        //   4. SVD(B) = U * S * V^T  →  optimal rotation R = U * V^T
        //   5. Convert R to quaternion Q
        //   6. Q represents rotation: mount frame → true horizontal frame
        
        if (bootstrap_measurements_.size() < 3) {
            MOUNT_LOG_WARN("Bootstrap calibration requires at least 3 measurements (got {})",
                     bootstrap_measurements_.size());
            return false;
        }
        
        try {
            // Set environmental parameters for atmospheric refraction
            astro_calc_->setEnvironmentalParams(
                bootstrap_measurements_.front().temperature,
                bootstrap_measurements_.front().pressure,
                bootstrap_measurements_.front().humidity);
            
            // Build cross-covariance matrix B (3x3)
            Eigen::Matrix3d B = Eigen::Matrix3d::Zero();
            double total_weight = 0.0;
            
            for (const auto& m : bootstrap_measurements_) {
                // Convert the measurement timestamp to Julian Date
                auto ms_since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
                    m.timestamp.time_since_epoch()).count();
                double jd = 2440587.5 + ms_since_epoch / 86400000.0;
                
                // Step 1: Convert the star's true sky position to horizontal.
                //
                // Two measurement sources, two different ground truths:
                //  - Manual/Hybrid: the operator physically centered the catalog
                //    target, so expected_* is the true sky position. observed_* is
                //    derived from the controller's current orientation quaternion
                //    (circular) and must NOT be used.
                //  - Plate-solve (observed_is_absolute=true): the mount was NOT
                //    centered on the catalog target (the pre-calibration slew is
                //    inaccurate), so observed_* is the true plate-solved position
                //    and expected_* would corrupt the fit by the slew error.
                double ra_hours = m.observed_is_absolute ? m.observed_ra : m.expected_ra;
                double dec_deg = m.observed_is_absolute ? m.observed_dec : m.expected_dec;
                
                // NOTE (refraction frame, deliberate): apply_refraction=true
                // fits the quaternion Q in the APPARENT horizontal frame.  This
                // keeps equatorialToMountOrientation()/mountOrientationToEquatorial()
                // symmetric and makes the mount point at where the star actually
                // appears.  The residual rate bias this introduces is arcsec/hour
                // and is bounded by the closed-loop absolute-target corrections in
                // the tracking loop (see computeMountFrameRates).
                auto [true_alt, true_az] = astro_calc_->equatorialToHorizontal(
                    ra_hours, dec_deg, jd, true);
                
                // Convert alt/az to a unit vector in the true horizontal frame
                // using the SAME component convention as equatorialToMountOrientation()
                // and mountOrientationToHorizontal(): x=North, y=East, z=Up
                // (azimuth measured from North through East, matching SOFA iauHd2ae).
                // The previous x=East/y=North layout was inconsistent with those
                // transforms, so an estimated non-identity quaternion was applied
                // in the wrong basis and CASUAL tracking drifted after calibration.
                double alt_rad = true_alt * M_PI / 180.0;
                double az_rad = true_az * M_PI / 180.0;
                Eigen::Vector3d horiz_vec(
                    std::cos(az_rad) * std::cos(alt_rad),   // North
                    std::sin(az_rad) * std::cos(alt_rad),   // East
                    std::sin(alt_rad)                        // Up
                );
                
                // Step 2: Convert mount position (mount_ha = axis1, mount_dec = axis2)
                // to a unit vector in mount frame using the configured axis
                // convention. Same component convention as above (x=North-like,
                // y=East-like, z=Up-like).
                double axis1_deg = m.mount_ha;
                double axis2_deg = m.mount_dec;
                double a1_rad = axis1_deg * M_PI / 180.0;
                double a2_rad = axis2_deg * M_PI / 180.0;
                double theta1_rad, theta2_rad;
                if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                    // axis1 = HA-like (θ2), axis2 = Dec-like (θ1)
                    theta1_rad = a2_rad;
                    theta2_rad = a1_rad;
                } else {
                    // axis1 = altitude-like (θ1), axis2 = azimuth-like (θ2)
                    theta1_rad = a1_rad;
                    theta2_rad = a2_rad;
                }
                Eigen::Vector3d mount_vec(
                    std::cos(theta1_rad) * std::cos(theta2_rad),   // North-like
                    std::cos(theta1_rad) * std::sin(theta2_rad),   // East-like
                    std::sin(theta1_rad)                           // Up-like
                );
                
                // Step 3: Accumulate B += mount_vec * horiz_vec^T
                // Use equal weights for all measurements.  NOTE: the mount↔sky
                // separation is EXPECTED to be large before calibration — the
                // uncalibrated mount frame is rotated relative to the sky frame,
                // and that unknown rotation is exactly what the SVD solves for.
                // Measurements must NOT be rejected based on this separation.
                B += mount_vec * horiz_vec.transpose();
                total_weight += 1.0;

                double dot = mount_vec.dot(horiz_vec);
                dot = std::max(-1.0, std::min(1.0, dot));
                const double sep_deg = std::acos(dot) * 180.0 / M_PI;
                MOUNT_LOG_INFO(
                    "Bootstrap meas: expected RA={:.6f}h Dec={:.4f}° "
                    "mount axis1={:.4f}° axis2={:.4f}° "
                    "true alt={:.4f}° az={:.4f}° | mount↔sky sep={:.3f}°",
                    m.expected_ra, m.expected_dec,
                    m.mount_ha, m.mount_dec,
                    true_alt, true_az, sep_deg);
            }
            
            // Step 4: SVD to find optimal rotation R = U * V^T (Wahba/Kabsch)
            Eigen::JacobiSVD<Eigen::Matrix3d> svd(B, Eigen::ComputeFullU | Eigen::ComputeFullV);
            
            // Check condition number of the cross-covariance matrix B.
            // If the ratio of smallest to largest singular value is too small,
            // the measurements are nearly collinear (e.g. all stars on the same
            // side of the sky) and the 3-DOF rotation cannot be uniquely resolved.
            // A condition number < 1e-6 means B is rank-deficient or nearly so.
            Eigen::Vector3d sv = svd.singularValues();
            double max_sv = sv(0);
            double min_sv = sv(2);
            double cond = (max_sv > 0.0) ? (min_sv / max_sv) : 0.0;
            const double MIN_COND = 1e-6;
            if (cond < MIN_COND) {
                MOUNT_LOG_ERROR("Bootstrap SVD ill-conditioned: "
                         "cond={:.2e} < min={:.2e}, sv=[{:.2e}, {:.2e}, {:.2e}]. "
                         "Star measurements are nearly collinear — the 3-DOF "
                         "orientation cannot be determined reliably. Distribute "
                         "calibration stars across the sky and retry.",
                         cond, MIN_COND, sv(0), sv(1), sv(2));
                return false;
            }
            
            // Wahba/Kabsch optimal rotation: R = U * V^T (NOT V * U^T — the
            // transposed order returns the inverse rotation).  B was built as
            // sum(mount_vec * horiz_vec^T), so R maps true-horizontal → mount.
            Eigen::Matrix3d R = svd.matrixU() * svd.matrixV().transpose();
            
            // Ensure proper rotation (det = +1) by flipping the last column of U
            // (equivalent to D = diag(1, 1, det(U)·det(V)) in Kabsch's form).
            if (R.determinant() < 0) {
                Eigen::Matrix3d U = svd.matrixU();
                U.col(2) = -U.col(2);
                R = U * svd.matrixV().transpose();
            }
            
            // Step 5: Convert rotation matrix R to quaternion Q = [qx, qy, qz, qw]
            double trace = R(0,0) + R(1,1) + R(2,2);
            double qx, qy, qz, qw;
            
            if (trace > 0.0) {
                double S = std::sqrt(trace + 1.0) * 2.0;
                qw = 0.25 * S;
                qx = (R(2,1) - R(1,2)) / S;
                qy = (R(0,2) - R(2,0)) / S;
                qz = (R(1,0) - R(0,1)) / S;
            } else if (R(0,0) > R(1,1) && R(0,0) > R(2,2)) {
                double S = std::sqrt(1.0 + R(0,0) - R(1,1) - R(2,2)) * 2.0;
                qw = (R(2,1) - R(1,2)) / S;
                qx = 0.25 * S;
                qy = (R(0,1) + R(1,0)) / S;
                qz = (R(0,2) + R(2,0)) / S;
            } else if (R(1,1) > R(2,2)) {
                double S = std::sqrt(1.0 + R(1,1) - R(0,0) - R(2,2)) * 2.0;
                qw = (R(0,2) - R(2,0)) / S;
                qx = (R(0,1) + R(1,0)) / S;
                qy = 0.25 * S;
                qz = (R(1,2) + R(2,1)) / S;
            } else {
                double S = std::sqrt(1.0 + R(2,2) - R(0,0) - R(1,1)) * 2.0;
                qw = (R(1,0) - R(0,1)) / S;
                qx = (R(0,2) + R(2,0)) / S;
                qy = (R(1,2) + R(2,1)) / S;
                qz = 0.25 * S;
            }
            
            // Normalize quaternion
            double q_norm = std::sqrt(qx*qx + qy*qy + qz*qz + qw*qw);
            if (q_norm > 0.0) {
                qx /= q_norm; qy /= q_norm; qz /= q_norm; qw /= q_norm;
            }
            
            // Step 6: Store as estimated orientation
            config::MountOrientation estimated_q;
            estimated_q.quaternion = {{qx, qy, qz, qw}};
            bootstrap_estimated_orientation_ = estimated_q;
            
            // Compute residual error as the angular separation between the
            // mount-frame pointing direction recorded in the measurement and the
            // direction predicted from the catalog coordinates through the
            // estimated quaternion.  Comparing raw angles directly is wrong: the
            // Dec-like axis is reported folded/wrapped to [0°, 360°), while
            // equatorialToMountOrientation() returns it in [-90°, 90°] — a
            // perfectly good fit would then report a spurious ±360° residual.
            double residual_sum_sq = 0.0;
            for (const auto& m : bootstrap_measurements_) {
                auto ms_since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
                    m.timestamp.time_since_epoch()).count();
                double jd = 2440587.5 + ms_since_epoch / 86400000.0;
                
                // Expected mount position from the catalog sky position using the
                // estimated Q (expected_* is the ground-truth star position).
                auto [expected_axis1, expected_axis2] = astro_calc_->equatorialToMountOrientation(
                    m.expected_ra, m.expected_dec, jd,
                    estimated_q.quaternion,
                    config_.mount_config.axis_convention);

                double theta1_expected, theta2_expected;
                double theta1_measured, theta2_measured;
                if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                    // axis1 = HA-like (θ2), axis2 = Dec-like (θ1)
                    theta1_expected = expected_axis2 * M_PI / 180.0;
                    theta2_expected = expected_axis1 * M_PI / 180.0;
                    theta1_measured = m.mount_dec * M_PI / 180.0;
                    theta2_measured = m.mount_ha * M_PI / 180.0;
                } else {
                    // axis1 = altitude-like (θ1), axis2 = azimuth-like (θ2)
                    theta1_expected = expected_axis1 * M_PI / 180.0;
                    theta2_expected = expected_axis2 * M_PI / 180.0;
                    theta1_measured = m.mount_ha * M_PI / 180.0;
                    theta2_measured = m.mount_dec * M_PI / 180.0;
                }

                const auto unit_vec = [](double t1, double t2) {
                    return std::array<double, 3>{{
                        std::cos(t1) * std::cos(t2),
                        std::cos(t1) * std::sin(t2),
                        std::sin(t1)}};
                };
                const auto v_expected = unit_vec(theta1_expected, theta2_expected);
                const auto v_measured = unit_vec(theta1_measured, theta2_measured);
                double dot = v_expected[0] * v_measured[0] +
                             v_expected[1] * v_measured[1] +
                             v_expected[2] * v_measured[2];
                dot = std::max(-1.0, std::min(1.0, dot));
                const double sep_deg = std::acos(dot) * 180.0 / M_PI;
                residual_sum_sq += sep_deg * sep_deg;
            }
            double rms_error_deg = std::sqrt(residual_sum_sq / bootstrap_measurements_.size());
            bootstrap_estimated_quaternion_error_arcsec_ = rms_error_deg * 3600.0;

            const double BOOTSTRAP_RMS_WARN_ARCSEC = 60.0;
            if (bootstrap_estimated_quaternion_error_arcsec_ > BOOTSTRAP_RMS_WARN_ARCSEC) {
                MOUNT_LOG_WARN("Bootstrap fit RMS error {:.2f}\" exceeds {:.0f}\" — "
                               "orientation fit is poor. Re-calibrate with more, "
                               "better distributed stars.",
                               bootstrap_estimated_quaternion_error_arcsec_,
                               BOOTSTRAP_RMS_WARN_ARCSEC);
            }

            // Quality gate: reject the fit outright when the residual is so large
            // that the computed orientation cannot represent the real mount frame
            // (e.g. no Home/reference established — observed RMS ~36°).  Applying
            // such a fit previously set bootstrap_calibrated_=true and, with
            // auto_track_after_calibration, started sidereal tracking on a wrong
            // target (the "mount rotates after Sync" symptom).
            const double BOOTSTRAP_RMS_REJECT_ARCSEC = 3600.0;  // 1°
            if (bootstrap_estimated_quaternion_error_arcsec_ > BOOTSTRAP_RMS_REJECT_ARCSEC) {
                MOUNT_LOG_ERROR("Bootstrap calibration rejected by quality gate: "
                                "RMS={:.2f}\" exceeds {:.0f}\" (1°) — establish a "
                                "valid Home/reference and distribute calibration stars.",
                                bootstrap_estimated_quaternion_error_arcsec_,
                                BOOTSTRAP_RMS_REJECT_ARCSEC);
                return false;
            }
            
            // Apply estimated orientation to the mount
            mount_orientation_ = estimated_q;

            // EQUATORIAL mounts track in HA/Dec through home_offset_axis1/2,
            // which are established by Home() and refined by Sync — NOT through
            // the Wahba orientation quaternion computed above.  Applying a mean
            // home-offset correction here proved unreliable: the "Slew & Measure"
            // flow records measurements mid-slew (before the user re-centers the
            // object), so the mean offset is garbage and the next track commands a
            // large wrong slew ("mount spins on both axes after calibration").
            // Keep the stable commit-6cf433a behaviour and leave the home offsets
            // untouched here.
            
            // --- ALT_AZ caveat (plan §8.6) ---
            // For ALT_AZ mounts, the encoder altitude offset is a translation on the
            // celestial sphere (great-circle distance), not a pure 3D rotation about
            // a fixed axis. Wahba/SVD finds the best rotation approximation, but the
            // residual error will increase with the magnitude of the altitude offset.
            // Empirical guidance:
            //   - Offset < 5°   → post-calibration pointing error < 0.1°
            //   - Offset 5-10°  → pointing error 0.1-1.0°
            //   - Offset > 10°  → pointing error > 1.0° — consider TPOINT after bootstrap
            if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
                MOUNT_LOG_INFO("ALT_AZ bootstrap: encoder altitude offset is a translation on the "
                         "sphere, not a pure 3D rotation. Wahba/SVD finds the best rotation "
                         "approximation. RMS error={:.2f}\". For offsets >10\u00b0 re-pointing "
                         "error may exceed 1\u00b0. Consider TPoint after bootstrap for fine "
                         "correction.", bootstrap_estimated_quaternion_error_arcsec_);
            }
            
            std::string mount_type_str;
            switch (config_.mount_config.mount_type) {
                case config::MountType::CASUAL:    mount_type_str = "CASUAL"; break;
                case config::MountType::EQUATORIAL: mount_type_str = "EQUATORIAL"; break;
                case config::MountType::ALT_AZ:    mount_type_str = "ALT_AZ"; break;
                default:                   mount_type_str = "UNKNOWN"; break;
            }
            MOUNT_LOG_INFO("{} bootstrap calibration: Q=[{:.4f}, {:.4f}, {:.4f}, {:.4f}], "
                     "RMS error={:.2f}\"",
                     mount_type_str, qx, qy, qz, qw,
                     bootstrap_estimated_quaternion_error_arcsec_);
            
            bootstrap_calibrated_ = true;
            // A successful calibration ends the auto-bootstrap session even if
            // the proxy died before calling FinishAutomaticBootstrap().
            setAutoBootstrapActive(false);
            // Auto-switch gamepad to CELESTIAL mode after successful calibration
            if (gamepad_mode_ == 0) {
                setGamepadMode(1);
                MOUNT_LOG_INFO("Gamepad: auto-switched to CELESTIAL mode after bootstrap calibration");
            }
            if (!bootstrap_measurements_.empty()) {
                const auto& last = bootstrap_measurements_.back();
                autoTrackAfterCalibration(last.expected_ra, last.expected_dec);
            }
            return true;
            
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("Bootstrap calibration failed: {}", e.what());
            return false;
        }
    }
    
    bool isBootstrapCalibrated() const {
        return bootstrap_calibrated_;
    }

    bool setBootstrapMode(config::BootstrapMode mode) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        bootstrap_mode_ = mode;
        MOUNT_LOG_INFO("Bootstrap mode set to {}", static_cast<int>(mode));
        return true;
    }

    config::BootstrapMode getBootstrapMode() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return bootstrap_mode_;
    }

    static int64_t steadyNowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void setAutoBootstrapActive(bool active) {
        auto_bootstrap_active_.store(active, std::memory_order_release);
        // Set the timestamp on both transitions so a new session starts with a
        // fresh lease and a finish leaves a meaningful value behind.
        auto_bootstrap_last_activity_ms_.store(steadyNowMs(), std::memory_order_release);
    }

    bool isAutoBootstrapActive() const {
        if (!auto_bootstrap_active_.load(std::memory_order_acquire)) {
            return false;
        }
        const int64_t last = auto_bootstrap_last_activity_ms_.load(std::memory_order_acquire);
        if (last <= 0 || steadyNowMs() - last > kAutoBootstrapStaleMs) {
            return false;
        }
        return true;
    }

    void touchAutoBootstrapActivity() {
        if (auto_bootstrap_active_.load(std::memory_order_acquire)) {
            auto_bootstrap_last_activity_ms_.store(steadyNowMs(), std::memory_order_release);
        }
    }

    void clearBootstrapMeasurements() {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        bootstrap_measurements_.clear();
        bootstrap_calibrated_ = false;
        bootstrap_ra_correction_arcsec_ = 0.0;
        bootstrap_dec_correction_arcsec_ = 0.0;
        bootstrap_estimated_orientation_ = config::MountOrientation{};
        bootstrap_estimated_quaternion_error_arcsec_ = 0.0;
    }
    
    size_t getBootstrapMeasurementCount() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return bootstrap_measurements_.size();
    }
    
    double getBootstrapQuaternionErrorArcsec() const {
        return bootstrap_estimated_quaternion_error_arcsec_;
    }
    
    double getBootstrapRaCorrectionArcsec() const {
        return bootstrap_ra_correction_arcsec_;
    }
    
    double getBootstrapDecCorrectionArcsec() const {
        return bootstrap_dec_correction_arcsec_;
    }
    
    // Metrics and counters accessors
    size_t getSlewCount() const { return slew_count_; }
    size_t getTrackCount() const { return track_count_; }
    size_t getCalibrationCount() const { return calibration_count_; }
    size_t getTrackingIterationCount() const { return tracking_iteration_count_; }
    double getTotalUpdateTimeMs() const { return total_update_time_ms_; }
    
    // TPOINT calibration metrics accessors
    size_t getTPointMeasurementCount() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return tpoint_measurements_.size(); }
    double getTPointResidualRmsArcsec() const { return tpoint_residual_rms_arcsec_; }
    double getTPointResidualMaxArcsec() const { return tpoint_residual_max_arcsec_; }
    double getTPointChiSquared() const { return tpoint_chi_squared_; }
    
    // TPOINT calibration API
    bool addTPointMeasurement(double observed_ra, double observed_dec,
                              double expected_ra, double expected_dec,
                              double mount_ha, double mount_dec,
                              double temperature, double pressure,
                              double humidity,
                              double proper_motion_ra, double proper_motion_dec,
                              double parallax, double epoch) {
        // Store measurement for TPOINT calibration
        tpoint_measurements_.push_back({
            observed_ra, observed_dec, expected_ra, expected_dec,
            mount_ha, mount_dec, temperature, pressure, humidity,
            proper_motion_ra, proper_motion_dec, parallax, epoch, false,
            std::chrono::system_clock::now()
        });
        
        // Also add to the full TPointModel for QR-based fitting
        models::TPointModel::Measurement tpm;
        tpm.observed_ra = observed_ra;
        tpm.observed_dec = observed_dec;
        tpm.expected_ra = expected_ra;
        tpm.expected_dec = expected_dec;
        tpm.mount_ha = mount_ha;
        tpm.mount_dec = mount_dec;
        tpm.temperature = temperature;
        tpm.pressure = pressure;
        tpm.humidity = humidity;
        tpm.snr = 0.0;    // Would come from plate solver in production
        tpm.seeing = 0.0; // Would come from seeing monitor in production
        // Use current time as measurement timestamp
        tpm.timestamp = std::chrono::system_clock::now();
        // Compute Julian date from timestamp for proper motion and precession correction.
        // Julian date at Unix epoch (1970-01-01 00:00:00 UTC) = 2440587.5
        auto ts_sec = std::chrono::duration<double>(
            tpm.timestamp.time_since_epoch()).count();
        tpm.julian_date = 2440587.5 + ts_sec / 86400.0;
        tpm.proper_motion_ra = proper_motion_ra;
        tpm.proper_motion_dec = proper_motion_dec;
        tpoint_model_->addMeasurement(tpm);
        
        return true;
    }
    
    void clearTPointMeasurements() {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        tpoint_measurements_.clear();
        tpoint_model_->clearMeasurements();
        tpoint_calibrated_ = false;
    }
    
    bool runTPointCalibration() {
        {
            std::shared_lock<std::shared_mutex> lock(*state_mutex_);
            if (state_ == MountStatus::State::TRACKING ||
                state_ == MountStatus::State::MERIDIAN_FLIP) {
                MOUNT_LOG_WARN("TPOINT calibration rejected: mount is tracking or flipping");
                return false;
            }
        }

        if (tpoint_measurements_.size() < 3) {
            return false;
        }
        
        try {
            size_t n = tpoint_measurements_.size();
            bool fitted = false;
            // Which TPoint term subset the successful fit enabled.  Used by the
            // post-fit plausibility gate below so only terms the model actually
            // applies are sanity-checked (a stale coefficient left over from an
            // earlier rejected fit must not veto a clean level-0/level-1 fit).
            uint32_t fitted_terms = 0;
            
            // ============================================================
            // Progressive term expansion based on measurement count.
            // Uses tpoint_enabled_terms_ from config as the upper bound:
            // the controller never enables more terms than the user allows,
            // but progressively increases the enabled subset as more
            // measurements become available.
            // ============================================================
            
            uint32_t config_terms = tpoint_enabled_terms_;

            // Plausibility gate for the fitted systematic constants.  A bad fit
            // — most commonly from "Slew & Measure" recordings taken while the
            // axis is still moving — produces physically impossible constants
            // (tens of degrees of "index error", "non-perpendicularity" or
            // "polar error").  Once installed, computeTPointMountTarget() feeds
            // them straight back into the slew/track targets, and near the
            // celestial pole the tan(Dec) terms amplify them ~77× for Polaris,
            // which commands a large uncontrolled RA swing (the "mount spins on
            // RA while auto-driving to Polaris" symptom).  Real systematic
            // errors are sub-degree to a few degrees; reject implausible fits
            // instead of poisoning the model.
            constexpr double MAX_TPOINT_SYSTEMATIC_ARCSEC = 5.0 * 3600.0;
            auto tpoint_params_plausible =
                [=](const models::TPointModel::TPointParameters& p, uint32_t enabled) {
                    auto ok = [=](double v) {
                        return std::isfinite(v) &&
                               std::abs(v) <= MAX_TPOINT_SYSTEMATIC_ARCSEC;
                    };
                    if ((enabled & models::TPointTerms::INDEX_ERROR) && !ok(p.index_error))
                        return false;
                    if ((enabled & models::TPointTerms::COLLIMATION_ERROR) && !ok(p.collimation_error))
                        return false;
                    if ((enabled & models::TPointTerms::AXIS_NONPERP) && !ok(p.axis_nonperp))
                        return false;
                    if ((enabled & models::TPointTerms::POLAR_ALT) && !ok(p.polar_alt_error))
                        return false;
                    if ((enabled & models::TPointTerms::POLAR_AZ) && !ok(p.polar_az_error))
                        return false;
                    return true;
                };
            
            // ---- Level 5: Full config terms (n >= 28) ----
            // All terms the user has enabled. With DEFAULT_TERMS (~14 params)
            // or ALL_TERMS (~30+ params), requires ~28+ measurements.
            if (!fitted && n >= 28) {
                tpoint_model_->setEnabledTerms(config_terms);
                if (tpoint_model_->fitModel()) {
                    auto params = tpoint_model_->getParameters();
                    
                    MOUNT_LOG_INFO("TPOINT full model fit: RMS={:.2f} arcsec, "
                                   "Chi2={:.2f}, DOF={}, Cond={:.1f}",
                                   params.rms_error, params.chi_squared,
                                   params.degrees_of_freedom, params.condition_number);
                    
                    tpoint_residual_rms_arcsec_ = params.rms_error;
                    tpoint_residual_max_arcsec_ = params.max_error;
                    tpoint_chi_squared_ = params.chi_squared;
                    tpoint_mean_error_arcsec_ = params.mean_error;
                    
                    // Use all unused TPointModel methods for quality assessment
                    tpoint_quality_metrics_ = tpoint_model_->calculateQualityMetrics();
                    tpoint_covariance_matrix_ = tpoint_model_->getCovarianceMatrix();
                    tpoint_param_uncertainties_ = tpoint_model_->getParameterUncertainties();
                    
                    fitted_terms = config_terms;
                    fitted = true;
                }
            }
            
            // ---- Level 4: Full DEFAULT_TERMS (n >= 20) ----
            // The standard TPoint terms: IH,ID,NP,CH,MA,ME,TF,HF,RF
            // ~14 params → needs ~20 measurements for robust fit.
            if (!fitted && n >= 20) {
                uint32_t level4 = config_terms & (
                    models::TPointTerms::INDEX_ERROR |
                    models::TPointTerms::COLLIMATION_ERROR |
                    models::TPointTerms::AXIS_NONPERP |
                    models::TPointTerms::POLAR_ALT |
                    models::TPointTerms::POLAR_AZ |
                    models::TPointTerms::TUBE_FLEXURE_HA |
                    models::TPointTerms::TUBE_FLEXURE_DEC |
                    models::TPointTerms::TUBE_ROTATION |
                    models::TPointTerms::REFRACTION);
                // Only try if at least one bit is set
                if (level4 != 0) {
                    tpoint_model_->setEnabledTerms(level4);
                    if (tpoint_model_->fitModel()) {
                        auto params = tpoint_model_->getParameters();
                        MOUNT_LOG_INFO("TPOINT level4 fit (standard terms): RMS={:.2f} arcsec, "
                                       "Chi2={:.2f}, DOF={}", params.rms_error, params.chi_squared,
                                       params.degrees_of_freedom);
                        tpoint_residual_rms_arcsec_ = params.rms_error;
                        tpoint_residual_max_arcsec_ = params.max_error;
                        tpoint_chi_squared_ = params.chi_squared;
                        tpoint_mean_error_arcsec_ = params.mean_error;
                        tpoint_quality_metrics_ = tpoint_model_->calculateQualityMetrics();
                        tpoint_covariance_matrix_ = tpoint_model_->getCovarianceMatrix();
                        tpoint_param_uncertainties_ = tpoint_model_->getParameterUncertainties();
                        fitted_terms = level4;
                        fitted = true;
                    }
                }
            }
            
            // ---- Level 3: Extended medium (n >= 14) ----
            // Adds COLLIMATION_ERROR and TUBE_FLEXURE to the medium set.
            if (!fitted && n >= 14) {
                uint32_t level3 = config_terms & (
                    models::TPointTerms::INDEX_ERROR |
                    models::TPointTerms::COLLIMATION_ERROR |
                    models::TPointTerms::AXIS_NONPERP |
                    models::TPointTerms::POLAR_ALT |
                    models::TPointTerms::POLAR_AZ |
                    models::TPointTerms::TUBE_FLEXURE_HA |
                    models::TPointTerms::TUBE_FLEXURE_DEC |
                    models::TPointTerms::TUBE_ROTATION);
                if (level3 != 0) {
                    tpoint_model_->setEnabledTerms(level3);
                    if (tpoint_model_->fitModel()) {
                        auto params = tpoint_model_->getParameters();
                        MOUNT_LOG_INFO("TPOINT level3 fit (extended medium): RMS={:.2f} arcsec, "
                                       "Chi2={:.2f}, DOF={}", params.rms_error, params.chi_squared,
                                       params.degrees_of_freedom);
                        tpoint_residual_rms_arcsec_ = params.rms_error;
                        tpoint_residual_max_arcsec_ = params.max_error;
                        tpoint_chi_squared_ = params.chi_squared;
                        tpoint_mean_error_arcsec_ = params.mean_error;
                        tpoint_quality_metrics_ = tpoint_model_->calculateQualityMetrics();
                        tpoint_covariance_matrix_ = tpoint_model_->getCovarianceMatrix();
                        tpoint_param_uncertainties_ = tpoint_model_->getParameterUncertainties();
                        fitted_terms = level3;
                        fitted = true;
                    }
                }
            }
            
            // ---- Level 2: Medium dataset (n >= 12) ----
            // Basic terms: INDEX, AXIS_NONPERP, POLAR_ALT, POLAR_AZ, TUBE_FLEXURE
            if (!fitted && n >= 12) {
                uint32_t level2 = config_terms & (
                    models::TPointTerms::INDEX_ERROR |
                    models::TPointTerms::AXIS_NONPERP |
                    models::TPointTerms::POLAR_ALT |
                    models::TPointTerms::POLAR_AZ |
                    models::TPointTerms::TUBE_FLEXURE_HA |
                    models::TPointTerms::TUBE_FLEXURE_DEC);
                if (level2 != 0) {
                    tpoint_model_->setEnabledTerms(level2);
                    if (tpoint_model_->fitModel()) {
                        auto params = tpoint_model_->getParameters();
                        MOUNT_LOG_INFO("TPOINT level2 fit (medium): RMS={:.2f} arcsec, "
                                       "Chi2={:.2f}, DOF={}", params.rms_error, params.chi_squared,
                                       params.degrees_of_freedom);
                        tpoint_residual_rms_arcsec_ = params.rms_error;
                        tpoint_residual_max_arcsec_ = params.max_error;
                        tpoint_chi_squared_ = params.chi_squared;
                        tpoint_mean_error_arcsec_ = params.mean_error;
                        tpoint_quality_metrics_ = tpoint_model_->calculateQualityMetrics();
                        tpoint_covariance_matrix_ = tpoint_model_->getCovarianceMatrix();
                        tpoint_param_uncertainties_ = tpoint_model_->getParameterUncertainties();
                        fitted_terms = level2;
                        fitted = true;
                    }
                }
            }
            
            // ---- Level 1: Small dataset (n >= 10) ----
            // Minimal TPointModel fit with INDEX_ERROR only
            if (!fitted && n >= 10) {
                uint32_t level1 = config_terms & models::TPointTerms::INDEX_ERROR;
                if (level1 != 0) {
                    tpoint_model_->setEnabledTerms(level1);
                    if (tpoint_model_->fitModel()) {
                        auto params = tpoint_model_->getParameters();
                        MOUNT_LOG_INFO("TPOINT level1 fit (minimal): RMS={:.2f} arcsec",
                                       params.rms_error);
                        tpoint_residual_rms_arcsec_ = params.rms_error;
                        tpoint_residual_max_arcsec_ = params.max_error;
                        tpoint_chi_squared_ = params.chi_squared;
                        tpoint_mean_error_arcsec_ = params.mean_error;
                        tpoint_quality_metrics_ = tpoint_model_->calculateQualityMetrics();
                        tpoint_covariance_matrix_ = tpoint_model_->getCovarianceMatrix();
                        tpoint_param_uncertainties_ = tpoint_model_->getParameterUncertainties();
                        fitted_terms = level1;
                        fitted = true;
                    }
                }
            }
            
            // ---- Level 0: Very small dataset (3-9 measurements) ----
            // Compute a simple 3-parameter fit (IH, ID, NP) using Eigen QR directly.
            // This bypasses TPointModel's getMinMeasurements() floor of 10.
            if (!fitted && n >= 3) {
                // Build design matrix: [1, 0, 0] for RA (IH),
                // [0, 1, ha*15] for Dec (ID + NP*ha)
                Eigen::MatrixXd A(2 * static_cast<int>(n), 3);
                Eigen::VectorXd b(2 * static_cast<int>(n));
                
                for (size_t i = 0; i < n; ++i) {
                    const auto& m = tpoint_measurements_[i];
                    double ha_deg = m.mount_ha * 15.0;
                    
                    // RA residual row: y_ra = observed_ra - expected_ra [deg]
                    // Model: y_ra = IH
                    A(2 * static_cast<int>(i), 0) = 1.0;     // IH
                    A(2 * static_cast<int>(i), 1) = 0.0;     // ID (no effect on RA)
                    A(2 * static_cast<int>(i), 2) = 0.0;     // NP (no effect on RA)
                    b(2 * static_cast<int>(i)) = (m.observed_ra - m.expected_ra) * 15.0;
                    
                    // Dec residual row: y_dec = observed_dec - expected_dec [deg]
                    // Model: y_dec = ID + NP * ha
                    A(2 * static_cast<int>(i) + 1, 0) = 0.0;     // IH (no effect on Dec)
                    A(2 * static_cast<int>(i) + 1, 1) = 1.0;     // ID
                    A(2 * static_cast<int>(i) + 1, 2) = ha_deg;  // NP * ha
                    b(2 * static_cast<int>(i) + 1) = m.observed_dec - m.expected_dec;
                }
                
                // Solve using QR decomposition
                Eigen::ColPivHouseholderQR<Eigen::MatrixXd> qr(A);
                Eigen::VectorXd params = qr.solve(b);
                
                double ih = params(0);   // Index HA [deg]
                double id = params(1);   // Index Dec [deg]
                double np = params(2);   // Non-perpendicularity [deg/deg HA]
                
                MOUNT_LOG_INFO("TPOINT level0 fit (direct QR): IH={:.6f}°, ID={:.6f}°, NP={:.6f}",
                               ih, id, np);

                // Sanity-check the fitted constants before installing them.
                // The "Slew & Measure" flow records a measurement ~2 s after the
                // slew STARTS, often while the axis is still moving and far from
                // the target — so observed−expected is the remaining slew distance
                // (degrees, not arcseconds), IH/ID come out huge, and after
                // calibration computeTPointMountTarget() adds them straight back
                // to the tracking target: the mount slews far away ("uncontrolled
                // rotation after calibration").  A real index error is sub-degree;
                // reject implausible fits instead of poisoning the model.
                constexpr double MAX_INDEX_CORR_DEG = 2.0;
                if (!std::isfinite(ih) || !std::isfinite(id) ||
                    std::abs(ih) > MAX_INDEX_CORR_DEG ||
                    std::abs(id) > MAX_INDEX_CORR_DEG) {
                    MOUNT_LOG_WARN("TPOINT level0 fit rejected: IH={:.2f}°, ID={:.2f}° "
                                   "exceeds ±{:.1f}° — measurements likely recorded "
                                   "mid-slew. Re-center the object before adding the "
                                   "measurement.",
                                   ih, id, MAX_INDEX_CORR_DEG);
                    return false;
                }

                // Install the fitted constants into the TPointModel so the
                // controller's tracking/slew paths actually use them.  Without
                // this, tpoint_calibrated_ was set true while the model stayed
                // unfitted, and predictMountPosition() fell back to HA=0° —
                // which made startTracking() command a high-speed slew to the
                // meridian (the "axes spin after calibration" symptom).
                // IH → index_error (RA constant), ID → polar_alt_error
                // (Dec constant).  NP (linear-in-HA Dec term) has no exact
                // TPoint basis term and is deliberately omitted for safety.
                if (tpoint_model_) {
                    tpoint_model_->setIndexCorrection(ih * 3600.0, id * 3600.0);
                }
                
                // Compute residuals, RMS, max, chi-squared
                Eigen::VectorXd residuals = b - A * params;
                double sum_sq = residuals.squaredNorm();
                double rms = std::sqrt(sum_sq / (2.0 * static_cast<double>(n)));
                double mean_err = 0.0;
                double max_residual = 0.0;
                for (int i = 0; i < residuals.size(); ++i) {
                    double r = std::abs(residuals(i));
                    mean_err += r;
                    if (r > max_residual) max_residual = r;
                }
                mean_err /= static_cast<double>(residuals.size());
                
                MOUNT_LOG_INFO("TPOINT level0 fit: RMS={:.4f}° ({:.2f} arcsec)",
                               rms, rms * 3600.0);
                
                tpoint_residual_rms_arcsec_ = rms * 3600.0;
                tpoint_residual_max_arcsec_ = max_residual * 3600.0;
                tpoint_mean_error_arcsec_ = mean_err * 3600.0;
                tpoint_chi_squared_ = sum_sq * 3600.0 * 3600.0;
                fitted_terms = models::TPointTerms::INDEX_ERROR |
                               models::TPointTerms::COLLIMATION_ERROR |
                               models::TPointTerms::POLAR_ALT;
                fitted = true;
            }
            
            if (fitted && !tpoint_params_plausible(tpoint_model_->getParameters(),
                                                    fitted_terms)) {
                const auto p = tpoint_model_->getParameters();
                MOUNT_LOG_ERROR("TPOINT calibration rejected by plausibility gate: "
                                "fitted systematic terms exceed ±{:.0f}° "
                                "(IH={:.2f}\", CH={:.2f}\", NPAE={:.2f}\", "
                                "MA={:.2f}\", ME={:.2f}\") — measurements likely "
                                "recorded mid-slew. Re-center the object before "
                                "adding each measurement.",
                                MAX_TPOINT_SYSTEMATIC_ARCSEC / 3600.0,
                                p.index_error, p.collimation_error, p.axis_nonperp,
                                p.polar_alt_error, p.polar_az_error);
                return false;
            }

            if (!fitted) {
                MOUNT_LOG_WARN("TPOINT calibration could not fit with {} measurements", n);
                return false;
            }
            
            // ---- Post-fit quality assessment ----
            // Use calculateResidual() to check each measurement for outliers.
            // Any measurement with residual > 5*rms is flagged as a potential outlier.
            if (tpoint_residual_rms_arcsec_ > 0.0) {
                double outlier_threshold = 5.0 * tpoint_residual_rms_arcsec_;
                size_t outlier_count = 0;
                for (size_t i = 0; i < n && i < tpoint_measurements_.size(); ++i) {
                    const auto& m = tpoint_measurements_[i];
                    models::TPointModel::Measurement tpm;
                    tpm.observed_ra = m.observed_ra;
                    tpm.observed_dec = m.observed_dec;
                    tpm.expected_ra = m.expected_ra;
                    tpm.expected_dec = m.expected_dec;
                    tpm.mount_ha = m.mount_ha;
                    tpm.mount_dec = m.mount_dec;
                    double resid = tpoint_model_->calculateResidual(tpm);
                    if (resid > outlier_threshold) {
                        outlier_count++;
                        MOUNT_LOG_WARN("TPOINT outlier detected at measurement {}: residual={:.2f} arcsec",
                                       i, resid);
                    }
                }
                if (outlier_count > 0) {
                    MOUNT_LOG_INFO("TPOINT calibration: {} outliers detected (>{:.1f} arcsec)",
                                   outlier_count, outlier_threshold);
                }
            }
            
            // Compute and log all residuals summary
            auto all_residuals = tpoint_model_->getAllResiduals();
            if (!all_residuals.empty()) {
                double min_r = all_residuals[0], max_r = all_residuals[0];
                double sum_r = 0.0;
                for (auto r : all_residuals) {
                    sum_r += r;
                    if (r < min_r) min_r = r;
                    if (r > max_r) max_r = r;
                }
                double mean_r = sum_r / all_residuals.size();
                MOUNT_LOG_INFO("TPOINT residual summary: min={:.2f}, max={:.2f}, mean={:.2f} arcsec",
                               min_r, max_r, mean_r);
            }
            
            // Quality gate: do not activate a model whose residuals indicate a
            // failed or ill-conditioned fit (misaligned mount, bad measurements,
            // or an over-fit with outliers).
            constexpr double TPOINT_MAX_RMS_ARCSEC = 120.0;
            constexpr double TPOINT_MAX_MAX_ARCSEC = 360.0;
            if (tpoint_residual_rms_arcsec_ > TPOINT_MAX_RMS_ARCSEC ||
                tpoint_residual_max_arcsec_ > TPOINT_MAX_MAX_ARCSEC) {
                MOUNT_LOG_ERROR("TPOINT calibration rejected by quality gate: "
                                "RMS={:.2f} arcsec, max={:.2f} arcsec",
                                tpoint_residual_rms_arcsec_, tpoint_residual_max_arcsec_);
                tpoint_calibrated_ = false;
                return false;
            }

            tpoint_calibrated_ = true;
            calibration_count_++;
            if (!tpoint_measurements_.empty()) {
                const auto& last = tpoint_measurements_.back();
                autoTrackAfterCalibration(last.expected_ra, last.expected_dec);
            }
            return true;
            
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("TPOINT calibration failed: {}", e.what());
            return false;
        }
    }
    
    std::string getTPointParameters() const {
        json j;
        j["calibrated"] = tpoint_calibrated_;
        j["tpoint_measurement_count"] = tpoint_measurements_.size();
        j["enabled_terms_bitmask"] = tpoint_enabled_terms_;
        j["timestamp"] = std::chrono::system_clock::to_time_t(
            std::chrono::system_clock::now());
        
        if (tpoint_calibrated_) {
            auto tp_params = tpoint_model_->getParameters();
            
            // ---- Statistical summary ----
            j["rms_error_arcsec"] = tp_params.rms_error;
            j["max_error_arcsec"] = tp_params.max_error;
            j["mean_error_arcsec"] = tp_params.mean_error;
            j["chi_squared"] = tp_params.chi_squared;
            j["degrees_of_freedom"] = tp_params.degrees_of_freedom;
            j["condition_number"] = tp_params.condition_number;
            j["parameter_uncertainty_scale"] = tp_params.parameter_uncertainty_scale;
            j["calibration_temperature_celsius"] = tp_params.calibration_temperature;
            
            // ---- Fitted TPOINT basic error terms ----
            j["index_error_arcsec"] = tp_params.index_error;
            j["collimation_error_arcsec"] = tp_params.collimation_error;
            j["axis_nonperp_arcsec"] = tp_params.axis_nonperp;
            j["axis_nonperp_temp_coeff_arcsec_per_c"] = tp_params.axis_nonperp_temp_coeff;
            j["polar_alt_error_arcsec"] = tp_params.polar_alt_error;
            j["polar_az_error_arcsec"] = tp_params.polar_az_error;
            j["tube_flexure_ha_arcsec_per_rad"] = tp_params.tube_flexure_ha;
            j["tube_flexure_dec_arcsec_per_rad"] = tp_params.tube_flexure_dec;
            j["tube_rotation_arcsec"] = tp_params.tube_rotation;
            
            // ---- Worm / periodic error terms ----
            j["worm_period_error_arcsec"] = tp_params.worm_period_error;
            json wh_arr = json::array();
            for (auto h : tp_params.worm_harmonics) {
                wh_arr.push_back(h);
            }
            j["worm_harmonics"] = wh_arr;
            
            // ---- Encoder error terms ----
            j["encoder_error_ha_arcsec"] = tp_params.encoder_error_ha;
            j["encoder_error_dec_arcsec"] = tp_params.encoder_error_dec;
            json eh_ha = json::array();
            for (auto h : tp_params.encoder_harmonics_ha) {
                eh_ha.push_back(h);
            }
            j["encoder_harmonics_ha"] = eh_ha;
            json eh_dec = json::array();
            for (auto h : tp_params.encoder_harmonics_dec) {
                eh_dec.push_back(h);
            }
            j["encoder_harmonics_dec"] = eh_dec;
            
            // ---- Atmospheric refraction ----
            j["refraction_coeff"] = tp_params.refraction_coeff;
            j["refraction_temp_coeff"] = tp_params.refraction_temp_coeff;
            j["refraction_pressure_coeff"] = tp_params.refraction_pressure_coeff;
            
            // ---- Temperature-dependent terms ----
            j["temp_flexure_coeff_arcsec_per_c"] = tp_params.temp_flexure_coeff;
            j["temp_encoder_coeff_arcsec_per_c"] = tp_params.temp_encoder_coeff;
            
            // ---- Quality metrics from calculateQualityMetrics() ----
            if (!tpoint_quality_metrics_.empty()) {
                json qm = json::object();
                for (const auto& [key, val] : tpoint_quality_metrics_) {
                    qm[key] = val;
                }
                j["quality_metrics"] = qm;
            }
            
            // ---- Parameter uncertainties from getParameterUncertainties() ----
            if (!tpoint_param_uncertainties_.empty()) {
                json pu_arr = json::array();
                for (auto u : tpoint_param_uncertainties_) {
                    pu_arr.push_back(u);
                }
                j["parameter_uncertainties"] = pu_arr;
            }
            
            // ---- Covariance matrix summary (diagonal only for brevity) ----
            if (tpoint_covariance_matrix_.size() > 0) {
                json cov_diag = json::array();
                for (int i = 0; i < tpoint_covariance_matrix_.rows(); ++i) {
                    cov_diag.push_back(tpoint_covariance_matrix_(i, i));
                }
                j["covariance_diagonal"] = cov_diag;
                j["covariance_rows"] = tpoint_covariance_matrix_.rows();
                j["covariance_cols"] = tpoint_covariance_matrix_.cols();
            }
        }
        
        return j.dump();
    }
    
    std::vector<double> getRotationMatrix() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        // Calculate field rotation for alt-az and casual mounts
        // For equatorial mounts, field rotation is zero (except for atmospheric refraction)
        // For alt-az and casual mounts, field rotation = -ω * cos(φ) / sin(alt)
        // where ω is sidereal rate, φ is latitude, alt is mount-frame altitude-like axis
        
        if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
            // Equatorial mount: minimal field rotation (only atmospheric effects)
            // Return identity quaternion
            return {1.0, 0.0, 0.0, 0.0};
        } else {
            // Alt-Az and CASUAL mounts: calculate field rotation using mount-frame position
            // Field rotation rate = -15.041 * cos(latitude) / sin(altitude) arcsec/sec
            // where 15.041 arcsec/sec is sidereal rate.
            // For CASUAL mounts, axis1 = altitude-like, axis2 = azimuth-like in mount frame.
            
            double current_time = std::chrono::duration<double>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            
            // Canonical convention: axis1 = altitude(-like), axis2 = azimuth(-like)
            // for BOTH ALT_AZ and CASUAL (see docs/pl/analiza_typow_montazu.md §6.1).
            double alt = axis1_position_;  // altitude(-like) axis
            
            // NaN/Inf guard: IEEE 754 NaN < 1.0 is false, so a simple
            // `if (alt < 1.0)` would let NaN pass through unguarded.
            // Must use isfinite() first, THEN clamp to safe minimum.
            if (!std::isfinite(alt) || alt < 1.0) {
                alt = 1.0;
            }
            
            // Guard against extreme cos(lat) product causing overflow
            // even when lat is finite (e.g., config corruption)
            double lat_rad = config_.mount_config.latitude * M_PI / 180.0;
            if (!std::isfinite(config_.mount_config.latitude)) {
                lat_rad = 52.0 * M_PI / 180.0;  // default mid-latitude
            }
            
            // Calculate field rotation rate (radians/sec)
            double sidereal_rate_rad = 7.2921150e-5;  // Earth rotation rate in rad/s
            double alt_rad = alt * M_PI / 180.0;
            
            double field_rotation_rate = -sidereal_rate_rad * std::cos(lat_rad) / std::sin(alt_rad);
            
            // Clamp field rotation rate to prevent extreme values
            const double MAX_RATE_RAD = 20.0 * M_PI / 180.0;  // 20 deg/s
            field_rotation_rate = std::clamp(field_rotation_rate, -MAX_RATE_RAD, MAX_RATE_RAD);
            
            // Integrate rotation over time
            double last_time = last_field_rotation_time_;
            if (last_time == 0.0) last_time = current_time;
            double dt = current_time - last_time;
            last_field_rotation_time_ = current_time;
            
            double total_rotation = field_rotation_rate * dt;
            
            // Create rotation quaternion around Z axis (field rotation axis)
            // q = [cos(θ/2), 0, 0, sin(θ/2)] for rotation around Z
            double half_angle = total_rotation / 2.0;
            return {cos(half_angle), 0.0, 0.0, sin(half_angle)};
        }
    }
    
    void setEncodersEnabled(bool enable) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        encoders_active_ = enable;
    }
    
    void setEncoderType(bool absolute) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        encoder_absolute_ = absolute;
    }
    
    bool connectGuider(const std::string& connection_string) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        guider_active_ = true;
        guider_connection_ = connection_string;
        return true;
    }
    
    void disconnectGuider() {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        guider_active_ = false;
        guider_connection_.clear();
    }

    // Returns the on-sky declination [deg] of the current mount pointing.  The
    // guider RA correction is scaled by 1/cos(dec), which requires the TELESCOPE
    // declination, not the raw servo-degree axis2_position_.  For EQUATORIAL the
    // Dec-like axis is folded to [-90°, 90°]; for CASUAL the mount-frame angles
    // are transformed back through the orientation quaternion; for ALT_AZ the
    // (altitude, azimuth) axes are transformed back to equatorial.  Must be
    // called with state_mutex_ held.
    double currentTrackingDeclinationDeg() {
        const double axis1_tel = axis1_position_ / haGear();
        const double axis2_tel = axis2_position_ / decGear();
        double dec_deg = 0.0;

        if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
            dec_deg = foldDecLike(axis2_tel);
        } else if (config_.mount_config.mount_type == config::MountType::CASUAL) {
            const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
            auto eq = astro_calc_->mountOrientationToEquatorial(
                axis1_tel, axis2_tel, jd, mount_orientation_.quaternion,
                config_.mount_config.axis_convention);
            dec_deg = eq.second;
        } else {  // ALT_AZ
            const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
            auto eq = astro_calc_->horizontalToEquatorial(
                axis1_tel, axis2_tel, jd, false);
            dec_deg = eq.second;
        }

        if (!std::isfinite(dec_deg)) dec_deg = 0.0;
        return dec_deg;
    }

    void setPecCorrectionProvider(std::function<double(double)> provider) {
        pec_correction_provider_ = std::move(provider);
    }

    void applyGuiderCorrection(double ra_correction, double dec_correction) {
        // Fast check if tracking is active (under state_mutex_)
        bool is_tracking = false;
        {
            std::lock_guard<std::shared_mutex> state_lock(*state_mutex_);
            is_tracking = (state_ == MountStatus::State::TRACKING);
        }
        if (!is_tracking) return;
        
        // Lock rate mutex to modify delta corrections (read and reset by tracking loop)
        std::lock_guard<std::shared_mutex> lock(*rate_mutex_);
        
        // Clamp in arcseconds (same units as input, consistent with config).
        // RA and Dec corrections both arrive in arcseconds — no unit conversion needed
        // for clamping.
        //
        // NOTE: do NOT multiply by config_.tracking_config.guider_aggression here.
        // Every caller already supplies the FINAL correction the guider asked for:
        //   - ASCOM PulseGuide / INDI GuideNorth..West / LX200 :MGe.. : the driver
        //     converts the pulse duration at the declared 0.5× sidereal guide rate
        //     (PHD2 has already applied its aggressiveness when computing the pulse);
        //   - ST4 guider: St4Guider::correctionToPulseMs() scales the pulse duration
        //     by the ST4 aggression setting before emitting it.
        // Scaling again here made the applied guide speed half of the 0.5× reported
        // to PHD2, so RA calibration (step size derived from the reported rate) moved
        // the star only half as far as expected and could fail with "star did not
        // move enough".
        const double max_correction_arcsec = config_.tracking_config.guider_max_correction;
        ra_correction = std::clamp(ra_correction,
                                   -max_correction_arcsec,
                                   max_correction_arcsec);
        dec_correction = std::clamp(dec_correction,
                                    -max_correction_arcsec,
                                    max_correction_arcsec);
        
        // Write to delta variables as POSITION OFFSETS (degrees), not rate offsets.
        // The tracking loop applies these directly to axis positions (not through rates),
        // which makes the correction magnitude independent of loop frequency (dt).
        //
        // The corrections are ARC-SECONDS OF AXIS ANGLE:
        //   - ASCOM/INDI/LX200/ST4 convert a timed pulse using the declared 0.5×
        //     sidereal guide rate: 7.5205 arcsec of axis rotation per second of pulse;
        //   - PHD2 already folds the declination projection (cos δ) into its calibrated
        //     pixels-per-ms rate when it computes the pulse duration, so the RA/HA axis
        //     must rotate by exactly ra_correction arcsec — no extra 1/cos(δ) factor here.
        // The previous conversion (ra_correction * 15 / 3600 / cos δ) treated the input
        // as seconds of RA time and added a second declination projection, amplifying
        // RA pulses by 15/cos(δ) (15× at the equator, ~21× at Dec 45°) — a calibration
        // step moved the star several times further than planned.
        // Guide pulses must be EXECUTED at the 0.5x sidereal guide rate
        // (7.5205 arcsec/s), not chased at the slow tracking position-profile
        // velocity.  Convert each correction into a signed velocity command
        // lasting the equivalent pulse duration (arcsec / 7.5205 arcsec/s).
        // The tracking loop applies the velocity and folds the displacement
        // into the persistent position offset.
        // Configurable guide rate (default 0.5× sidereal = 7.5205 arcsec/s).
        // Professional mounts expose this as the guide speed; PHD2/INDI/ST4
        // must report the SAME rate so pulse durations convert correctly.
        const double kGuiderRateArcsecPerSec =
            (config_.tracking_config.guider_rate_arcsec_per_sec > 0.0)
                ? config_.tracking_config.guider_rate_arcsec_per_sec
                : 0.5 * 15.041067;
        const double ha_gear_g = haGear();
        const double dec_gear_g = decGear();
        if (ra_correction != 0.0) {
            guide_rate_axis1_ = std::copysign(kGuiderRateArcsecPerSec / 3600.0 * ha_gear_g,
                                              ra_correction);
            guide_remaining_s_axis1_ = std::abs(ra_correction) / kGuiderRateArcsecPerSec;
        }
        if (dec_correction != 0.0) {
            guide_rate_axis2_ = std::copysign(kGuiderRateArcsecPerSec / 3600.0 * dec_gear_g,
                                              dec_correction);
            guide_remaining_s_axis2_ = std::abs(dec_correction) / kGuiderRateArcsecPerSec;
        }
        if (ra_correction != 0.0 || dec_correction != 0.0) {
            // Let the drive-stall detector know the target was deliberately
            // shifted (see the stall block in the tracking loop).
            last_guider_correction_ms_.store(steadyNowMs(), std::memory_order_relaxed);
            // Diagnostic: log the incoming correction and the velocity
            // pulse derived from it so PHD2/ASCOM guide behaviour can be
            // verified from the journal.
            MOUNT_LOG_INFO("Guider correction: dRA={:.3f}\" dDec={:.3f}\" -> rate1={:.4f}°/s rem1={:.3f}s rate2={:.4f}°/s rem2={:.3f}s",
                           ra_correction, dec_correction,
                           guide_rate_axis1_, guide_remaining_s_axis1_,
                           guide_rate_axis2_, guide_remaining_s_axis2_);
        }
    }
    
    std::tuple<double, double, double> determinePolePosition(double duration_hours) {
        MOUNT_LOG_INFO("Determining pole position (duration={:.1f}h)", duration_hours);
        
        // If TPoint calibration is available, extract polar alignment error
        // from the fitted POLAR_ALT (me) and POLAR_AZ (ma) terms.
        if (tpoint_calibrated_ && tpoint_model_) {
            auto params = tpoint_model_->getParameters();
            double polar_alt_err_arcsec = params.polar_alt_error;   // me: polar altitude error
            double polar_az_err_arcsec  = params.polar_az_error;    // ma: polar azimuth error
            
            // Convert angular error to corrected pole position:
            //   polar_alt_error: the mount's polar axis is offset in altitude
            //     -> corrected_lat = configured_lat - me_arcsec / 3600.0
            //   polar_az_error: the mount's polar axis is offset in azimuth
            //     -> projected onto longitude as: ma_arcsec / (3600.0 * cos(lat))
            double lat_rad = config_.mount_config.latitude * M_PI / 180.0;
            double cos_lat = std::cos(lat_rad);
            
            // Guard against polar singularity: cos(lat) → 0 when lat → ±90°,
            // making the longitude correction 1/cos(lat) → ∞.  Clamp to a
            // minimum of cos(89°) ≈ 0.01745, corresponding to a maximum
            // sensible longitude correction of ~1.1° per arcsecond of azimuth
            // error — already well beyond any real TPoint-based correction.
            const double MIN_COS_LAT = std::cos(89.0 * M_PI / 180.0); // ≈ 0.01745
            if (std::abs(cos_lat) < MIN_COS_LAT) {
                MOUNT_LOG_WARN("TPoint polar singularity guard: cos(lat)={:.6f} for lat={:.2f}° — "
                               "clamping to {:.6f} for longitude projection",
                               cos_lat, config_.mount_config.latitude, std::copysign(MIN_COS_LAT, cos_lat));
                cos_lat = std::copysign(MIN_COS_LAT, cos_lat);
            }
            
            double corrected_lat  = config_.mount_config.latitude  - polar_alt_err_arcsec / 3600.0;
            double corrected_lon  = config_.mount_config.longitude - polar_az_err_arcsec / (3600.0 * cos_lat);
            
            // Estimate accuracy from TPoint quality metrics or covariance
            double accuracy_arcsec = 30.0; // fallback default
            if (!tpoint_param_uncertainties_.empty()) {
                // Use mean parameter uncertainty as accuracy bound
                double sum = 0.0;
                for (double u : tpoint_param_uncertainties_) sum += u;
                accuracy_arcsec = sum / tpoint_param_uncertainties_.size();
            }
            auto qmetrics = tpoint_model_->calculateQualityMetrics();
            auto it = qmetrics.find("rms_residual");
            if (it != qmetrics.end() && it->second > 0.0) {
                // Accuracy cannot be better than RMS residual / sqrt(n_params)
                double rms = it->second;
                accuracy_arcsec = std::max(accuracy_arcsec, rms * 0.5);
            }
            // Scale accuracy by duration (longer drift measurement = better accuracy)
            accuracy_arcsec = std::max(accuracy_arcsec / std::sqrt(duration_hours + 1.0), 1.0);
            
            MOUNT_LOG_INFO("TPoint polar error: alt={:.1f}\", az={:.1f}\"  ->  corrected pole: lat={:.6f}°, lon={:.6f}°  (accuracy={:.1f}\")",
                     polar_alt_err_arcsec, polar_az_err_arcsec,
                     corrected_lat, corrected_lon, accuracy_arcsec);
            
            return {corrected_lat, corrected_lon, accuracy_arcsec};
        }
        
        // -----------------------------------------------------------------------
        // Full drift-alignment procedure (no TPoint calibration available)
        //
        // Classical drift alignment uses two stars on the celestial equator:
        //   Star 1 — at the meridian (HA = 0h)  → measures polar ALTITUDE error
        //   Star 2 — near the eastern/western horizon (HA ≈ ±6h) → measures polar AZIMUTH error
        //
        // At the celestial equator, declination drift per hour is:
        //   dDec/dt = polar_alt_error * cos(HA) + polar_az_error * sin(HA)
        //
        // Star 1 (HA=0h):  dDec₁/dt = polar_alt_error
        // Star 2 (HA=+6h): dDec₂/dt = polar_az_error  (cos=0, sin=1)
        // -----------------------------------------------------------------------
        MOUNT_LOG_INFO("Performing two-star drift alignment (no TPoint calibration)");
        
        // Compute current Local Sidereal Time for star selection
        double jd = core::AstronomicalCalculations::getCurrentJulianDate();
        double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
        while (lst < 0.0) lst += 24.0;
        while (lst >= 24.0) lst -= 24.0;
        
        // Map the user-provided duration to an actual physical wait per star.
        // The duration represents the total intended drift-measurement time; we
        // split it equally between the two stars but clamp to keep tests fast.
        // In production (duration_hours ≈ 0.5–2.0), this gives several seconds
        // per star — enough for the tracking loop to accumulate measurable drift.
        double wait_per_star_ms = std::clamp(duration_hours * 1800.0, 200.0, 5000.0);
        double actual_wait_hours = (wait_per_star_ms / 1000.0) / 3600.0;

        // ── Statistical significance threshold ──────────────────────────
        // A seconds-long drift window cannot resolve small polar errors: the
        // measured Dec drift is the difference of two single-point position
        // reads, each carrying encoder/measurement noise σ_pos, so the
        // drift-rate resolution is ~ sqrt(2)·σ_pos / actual_wait_hours.  A
        // measured drift below a few × that resolution is indistinguishable
        // from noise and MUST NOT be turned into a polar correction —
        // otherwise a perfectly aligned mount can "measure" a bogus
        // multi-arcminute pole error from a few seconds of encoder jitter
        // (amplified ~2000× by the /hour extrapolation).
        const double POS_READ_NOISE_ARCSEC = 2.0;  // single position-read noise (encoder jitter + stop tolerance)
        const double DRIFT_SIGMA = 5.0;            // 5σ → false-positive rate < 1e-6
        const double drift_noise_arcsec_h = std::sqrt(2.0) * POS_READ_NOISE_ARCSEC / actual_wait_hours;
        const double drift_deadband_arcsec_h = DRIFT_SIGMA * drift_noise_arcsec_h;
        MOUNT_LOG_DEBUG("Drift alignment significance gate: wait={:.1f}ms -> deadband={:.1f}\"/h",
                        wait_per_star_ms, drift_deadband_arcsec_h);

        // ===================================================================
        // STAR 1 — Meridian (HA = 0h, Dec = 0°) → polar altitude error
        // ===================================================================
        double star1_ra  = lst;    // RA = LST → HA = 0h
        double star1_dec = 0.0;    // Celestial equator
        
        // Stop any ongoing movement before we begin
        stop();
        joinWorkThread();
        
        MOUNT_LOG_INFO("Drift alignment: slewing to star 1 (RA={:.4f}h, Dec={:.1f}°) "
                       "at meridian for altitude error measurement",
                       star1_ra, star1_dec);
        
        if (!slewToEquatorial(star1_ra, star1_dec)) {
            MOUNT_LOG_ERROR("Drift alignment FAILED: cannot slew to meridian star");
            return {config_.mount_config.latitude, config_.mount_config.longitude, 600.0};
        }
        
        // Wait for slew to complete (poll state_ in short intervals)
        {
            const int POLL_MS  = 50;
            const int TIMEOUT_MS = 120000;
            int elapsed = 0;
            while (elapsed < TIMEOUT_MS) {
                std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));
                elapsed += POLL_MS;
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                if (state_ == MountStatus::State::IDLE) break;
            }
        }
        
        // Record initial declination
        double initial_dec;
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            initial_dec = axis2_position_;
        }
        
        MOUNT_LOG_INFO("Drift alignment: tracking star 1 for {:.1f} ms to measure Dec drift",
                       wait_per_star_ms);
        
        if (!startTracking(star1_ra, star1_dec, config::TrackingMode::SIDEREAL)) {
            MOUNT_LOG_ERROR("Drift alignment FAILED: cannot start tracking at star 1");
            return {config_.mount_config.latitude, config_.mount_config.longitude, 600.0};
        }
        
        // Let the tracking loop run for the measurement period.
        // In simulation, axis2_rate_=0 for sidereal tracking so Dec stays constant;
        // on real hardware, any polar misalignment causes Dec drift proportional
        // to polar_alt_error * cos(HA) which at HA=0 gives polar_alt_error directly.
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(wait_per_star_ms)));
        
        // Stop tracking and read final Dec
        stop();
        
        double final_dec;
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            final_dec = axis2_position_;
        }
        
        double dec_drift1_arcsec   = (final_dec - initial_dec) * 3600.0;
        double polar_alt_err_asec_h = dec_drift1_arcsec / actual_wait_hours;

        // Gate out sub-resolution drift — see significance threshold above.
        if (std::abs(polar_alt_err_asec_h) < drift_deadband_arcsec_h) polar_alt_err_asec_h = 0.0;

        MOUNT_LOG_INFO("Drift alignment star 1: dec {:.4f}° -> {:.4f}°  drift = {:.2f}\"/h -> polar_alt_error = {:.2f}\"/h",
                 initial_dec, final_dec, polar_alt_err_asec_h, polar_alt_err_asec_h);
        
        // ===================================================================
        // STAR 2 — Eastern horizon (HA = +6h, Dec = 0°) → polar azimuth error
        // ===================================================================
        double star2_ra  = lst + 6.0;   // RA + 6h → HA = -6h (east)
        if (star2_ra >= 24.0) star2_ra -= 24.0;
        double star2_dec = 0.0;         // Celestial equator
        
        MOUNT_LOG_INFO("Drift alignment: slewing to star 2 (RA={:.4f}h, Dec={:.1f}°) "
                       "at HA=+6h for azimuth error measurement",
                       star2_ra, star2_dec);
        
        if (!slewToEquatorial(star2_ra, star2_dec)) {
            MOUNT_LOG_WARN("Drift alignment: cannot slew to horizon star — "
                           "returning altitude-only correction");
            double lat_rad = config_.mount_config.latitude * M_PI / 180.0;
            double cos_lat = std::cos(lat_rad);
            double corrected_lat = config_.mount_config.latitude - polar_alt_err_asec_h / 3600.0;
            double accuracy = std::max(std::abs(polar_alt_err_asec_h) + 30.0, 60.0);
            return {corrected_lat, config_.mount_config.longitude, accuracy};
        }
        
        // Wait for second slew to complete
        {
            const int POLL_MS  = 50;
            const int TIMEOUT_MS = 120000;
            int elapsed = 0;
            while (elapsed < TIMEOUT_MS) {
                std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));
                elapsed += POLL_MS;
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                if (state_ == MountStatus::State::IDLE) break;
            }
        }
        
        // Record initial Dec for star 2
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            initial_dec = axis2_position_;
        }
        
        MOUNT_LOG_INFO("Drift alignment: tracking star 2 for {:.1f} ms to measure Dec drift",
                       wait_per_star_ms);
        
        if (!startTracking(star2_ra, star2_dec, config::TrackingMode::SIDEREAL)) {
            MOUNT_LOG_WARN("Drift alignment: cannot track star 2 — "
                           "returning altitude-only correction");
            double lat_rad = config_.mount_config.latitude * M_PI / 180.0;
            double cos_lat = std::cos(lat_rad);
            double corrected_lat = config_.mount_config.latitude - polar_alt_err_asec_h / 3600.0;
            return {corrected_lat, config_.mount_config.longitude, 60.0};
        }
        
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(wait_per_star_ms)));
        
        stop();
        
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            final_dec = axis2_position_;
        }
        
        double dec_drift2_arcsec   = (final_dec - initial_dec) * 3600.0;
        // At HA = -6h (star 2 RA = LST + 6), the Dec drift equation gives:
        //   dDec/dt = polar_alt_error * cos(-90°) + polar_az_error * sin(-90°)
        //   dDec/dt = -polar_az_error
        double polar_az_err_asec_h  = -dec_drift2_arcsec / actual_wait_hours;

        // Gate out sub-resolution drift — see significance threshold above.
        if (std::abs(polar_az_err_asec_h) < drift_deadband_arcsec_h) polar_az_err_asec_h = 0.0;

        MOUNT_LOG_INFO("Drift alignment star 2: dec {:.4f}° -> {:.4f}°  drift = {:.2f}\"/h -> polar_az_error = {:.2f}\"/h",
                 initial_dec, final_dec, polar_az_err_asec_h, polar_az_err_asec_h);
        
        // ===================================================================
        // Compute corrected pole position
        // ===================================================================
        double lat_rad    = config_.mount_config.latitude * M_PI / 180.0;
        double cos_lat    = std::cos(lat_rad);
        
        // Guard against polar singularity: cos(lat) → 0 when lat → ±90°,
        // making the longitude correction 1/cos(lat) → ∞.  Clamp to a
        // minimum of cos(89°) ≈ 0.01745, corresponding to a maximum
        // sensible longitude correction of ~1.1° per arcsecond of azimuth
        // error — already well beyond any real drift-alignment scenario.
        const double MIN_COS_LAT = std::cos(89.0 * M_PI / 180.0); // ≈ 0.01745
        if (std::abs(cos_lat) < MIN_COS_LAT) {
            MOUNT_LOG_WARN("Polar singularity guard: cos(lat)={:.6f} for lat={:.2f}° — "
                           "clamping to {:.6f} for longitude projection",
                           cos_lat, config_.mount_config.latitude, std::copysign(MIN_COS_LAT, cos_lat));
            cos_lat = std::copysign(MIN_COS_LAT, cos_lat);
        }
        
        double corrected_lat  = config_.mount_config.latitude  - polar_alt_err_asec_h / 3600.0;
        double corrected_lon  = config_.mount_config.longitude - polar_az_err_asec_h / (3600.0 * cos_lat);
        
        // Accuracy estimate: bounded by measurement noise and drift consistency.
        // Longer duration_hours improves the effective signal-to-noise ratio.
        double accuracy_arcsec = std::max(
            15.0 / std::sqrt(duration_hours + 0.1),                          // shot noise floor
            std::hypot(polar_alt_err_asec_h, polar_az_err_asec_h) * 0.05 + 5.0  // 5% of measured error + floor
        );
        
        MOUNT_LOG_INFO("Drift alignment complete: alt_err={:.1f}\"/h, az_err={:.1f}\"/h  "
                       "-> corrected pole: lat={:.6f}°, lon={:.6f}°  (accuracy={:.1f}\")",
                 polar_alt_err_asec_h, polar_az_err_asec_h,
                 corrected_lat, corrected_lon, accuracy_arcsec);
        
        return {corrected_lat, corrected_lon, accuracy_arcsec};
    }
    
    bool saveState(const std::string& filename) const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        json state;
        
        state["axis1_position"] = axis1_position_;
        state["axis2_position"] = axis2_position_;
        state["home_offset_axis1"] = home_offset_axis1_;
        state["home_offset_axis2"] = home_offset_axis2_;
        state["axis1_target"] = axis1_target_;
        state["axis2_target"] = axis2_target_;
        state["state"] = static_cast<int>(state_);
        state["encoders_active"] = encoders_active_;
        state["guider_active"] = guider_active_;
        state["homed"] = homed_;
        state["tpoint_calibrated"] = tpoint_calibrated_;
        state["bootstrap_calibrated"] = bootstrap_calibrated_;
        state["encoder_absolute"] = encoder_absolute_;
        // Read env params under env_mutex_ — setEnvironmentalParams() writes
        // them under this lock and forwards them to astro_calc_ concurrently.
        {
            std::shared_lock<std::shared_mutex> env_lock(*env_mutex_);
            state["env_temperature"] = env_temperature_;
            state["env_pressure"] = env_pressure_;
            state["env_humidity"] = env_humidity_;
        }
        state["pier_side"] = pier_side_;
        state["meridian_flipped"] = meridian_flipped_;
        state["tpoint_enabled_terms"] = static_cast<int>(tpoint_enabled_terms_);
        state["guider_connection"] = guider_connection_;
        state["tracking_error_ra"] = tracking_error_ra_;
        state["tracking_error_dec"] = tracking_error_dec_;
        
        // Mount orientation quaternion [qx, qy, qz, qw] — critical for CASUAL mounts
        state["mount_orientation_qx"] = mount_orientation_.quaternion[0];
        state["mount_orientation_qy"] = mount_orientation_.quaternion[1];
        state["mount_orientation_qz"] = mount_orientation_.quaternion[2];
        state["mount_orientation_qw"] = mount_orientation_.quaternion[3];
        
        state["timestamp"] = std::chrono::system_clock::to_time_t(
            std::chrono::system_clock::now());
        
        // ---- Persist TPointModel to a companion file ----
        if (tpoint_calibrated_ && tpoint_model_) {
            std::string tpoint_file = filename + ".tpoint";
            if (tpoint_model_->saveToFile(tpoint_file)) {
                state["tpoint_model_file"] = tpoint_file;
                MOUNT_LOG_DEBUG("TPOINT model saved to {}", tpoint_file);
            } else {
                MOUNT_LOG_WARN("Failed to save TPOINT model to {}", tpoint_file);
            }
        }
        
        // Ensure the parent directory exists before opening the file.
        std::filesystem::path parent_dir = std::filesystem::path(filename).parent_path();
        if (!parent_dir.empty()) {
            std::filesystem::create_directories(parent_dir);
        }
        
        std::ofstream file(filename);
        if (!file.is_open()) {
            return false;
        }
        
        file << state.dump(4);
        return true;
    }
    
    bool loadState(const std::string& filename) {
        std::ifstream file(filename);
        if (!file.is_open()) {
            return false;
        }
        
        try {
            json state = json::parse(file);
            
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                
                axis1_position_ = state.value("axis1_position", 0.0);
                axis2_position_ = state.value("axis2_position", 0.0);
                home_offset_axis1_ = state.value("home_offset_axis1", 0.0);
                home_offset_axis2_ = state.value("home_offset_axis2", 0.0);
                homed_ = state.value("homed", false);
                axis1_target_ = state.value("axis1_target", 0.0);
                axis2_target_ = state.value("axis2_target", 0.0);

                // A persisted absolute HA coordinate outside the configured
                // limits usually means the state was written by a version that
                // folded the HA axis (or the mount was moved by hand).  Never
                // silently re-wrap a cable-limiting coordinate — surface it so
                // the operator can Home/Sync before tracking.
                if (homed_ && config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                    const double ha_tel_deg = axis1_position_ / haGear();
                    if (ha_tel_deg < config_.safety_config.soft_limit_axis1_min ||
                        ha_tel_deg > config_.safety_config.soft_limit_axis1_max) {
                        MOUNT_LOG_WARN("Restored HA coordinate {:.2f}° is outside the soft "
                                       "limits ({:.1f}°..{:.1f}°); Home/Sync is required "
                                       "before tracking.",
                                       ha_tel_deg,
                                       config_.safety_config.soft_limit_axis1_min,
                                       config_.safety_config.soft_limit_axis1_max);
                    }
                }
                
                int state_int = state.value("state", 0);
                if (state_int >= 0 && state_int <= 7) {
                    state_ = static_cast<MountStatus::State>(state_int);
                }
                
                encoders_active_ = state.value("encoders_active", false);
                guider_active_ = state.value("guider_active", false);
                tpoint_calibrated_ = state.value("tpoint_calibrated", false);
                bootstrap_calibrated_ = state.value("bootstrap_calibrated", false);
                encoder_absolute_ = state.value("encoder_absolute", false);
                // Write env params under env_mutex_ and forward to astro_calc_
                // so refraction calculations use the restored values.
                {
                    std::lock_guard<std::shared_mutex> env_lock(*env_mutex_);
                    env_temperature_ = state.value("env_temperature", 15.0);
                    env_pressure_ = state.value("env_pressure", 1013.25);
                    env_humidity_ = state.value("env_humidity", 0.5);
                }
                
                pier_side_ = state.value("pier_side", 1);
                meridian_flipped_ = state.value("meridian_flipped", false);
                tpoint_enabled_terms_ = static_cast<uint32_t>(state.value("tpoint_enabled_terms", 0));
                guider_connection_ = state.value("guider_connection", "");
                tracking_error_ra_ = state.value("tracking_error_ra", 0.0);
                tracking_error_dec_ = state.value("tracking_error_dec", 0.0);
                
                // Restore mount orientation quaternion
                mount_orientation_.quaternion[0] = state.value("mount_orientation_qx", 0.0);
                mount_orientation_.quaternion[1] = state.value("mount_orientation_qy", 0.0);
                mount_orientation_.quaternion[2] = state.value("mount_orientation_qz", 0.0);
                mount_orientation_.quaternion[3] = state.value("mount_orientation_qw", 1.0);
            }
            
            // Forward restored env params to AstronomicalCalculations outside
            // state_mutex_ scope to minimize lock nesting depth.
            if (astro_calc_) {
                astro_calc_->setEnvironmentalParams(
                    state.value("env_temperature", 15.0),
                    state.value("env_pressure", 1013.25),
                    state.value("env_humidity", 0.5));
            }
            
            // ---- Restore TPointModel from companion file ----
            if (tpoint_model_) {
                std::string tpoint_file = state.value("tpoint_model_file", filename + ".tpoint");
                if (tpoint_model_->loadFromFile(tpoint_file)) {
                    // Re-apply the enabled terms bitmask after loading
                    tpoint_model_->setEnabledTerms(tpoint_enabled_terms_);
                    MOUNT_LOG_INFO("TPOINT model loaded from {}", tpoint_file);
                } else {
                    // If load fails, try the default companion path
                    tpoint_file = filename + ".tpoint";
                    if (tpoint_model_->loadFromFile(tpoint_file)) {
                        tpoint_model_->setEnabledTerms(tpoint_enabled_terms_);
                        MOUNT_LOG_INFO("TPOINT model loaded from default {}", tpoint_file);
                    } else {
                        MOUNT_LOG_DEBUG("No TPOINT model file found at {}", tpoint_file);
                    }
                }
            }
            
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    // Persist only the Home reference frame (offsets + homed flag) to a
    // dedicated sidecar file.  This is intentionally separate from saveState()
    // (which also snapshots transient positions/targets) so a runtime save
    // never overwrites the user configuration and never restores stale axis
    // positions on the next start.
    bool persistHomeState() const {
        // NOTE: variant 5 is currently disabled — the call site was removed.
        // Re-enable by restoring the persistHomeState() call in home().
        if (home_state_path_.empty()) return false;

        // NOTE: called with state_mutex_ already held (from home()); reads the
        // members directly without re-acquiring the lock.
        json j;
        j["home_offset_axis1"] = home_offset_axis1_;
        j["home_offset_axis2"] = home_offset_axis2_;
        j["homed"] = homed_;
        j["timestamp"] = static_cast<long long>(
            std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));

        std::filesystem::path parent = std::filesystem::path(home_state_path_).parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
        }
        std::ofstream file(home_state_path_);
        if (!file.is_open()) {
            MOUNT_LOG_WARN("Failed to persist Home state to {}", home_state_path_);
            return false;
        }
        file << j.dump(4);
        MOUNT_LOG_INFO("Home state persisted to {} (offset1={:.2f}° offset2={:.2f}° homed={})",
                       home_state_path_, home_offset_axis1_, home_offset_axis2_, homed_);
        return true;
    }

    // Restore the Home reference frame from the sidecar and rebuild the
    // telescope position from a FRESH absolute encoder read + the persisted
    // offset.  This makes the frame survive a restart without requiring the
    // drive to zero its multi-turn counter ("set zero point").
    bool restoreHomeState() {
        // NOTE: variant 5 is currently disabled — the call site was removed.
        // Re-enable by restoring the restoreHomeState() call in initialize().
        if (home_state_path_.empty()) return false;
        std::ifstream file(home_state_path_);
        if (!file.is_open()) return false;

        json j;
        try {
            j = json::parse(file);
        } catch (const std::exception&) {
            return false;
        }

        const double ho1 = j.value("home_offset_axis1", 0.0);
        const double ho2 = j.value("home_offset_axis2", 0.0);
        const bool homed = j.value("homed", false);
        if (!std::isfinite(ho1) || !std::isfinite(ho2)) return false;

        // Read the FRESH absolute drive position and rebuild the telescope
        // frame from the persisted offset.
        double raw1 = 0.0, raw2 = 0.0;
        bool have1 = false, have2 = false;
        if (hal_axis1_encoder_) {
            const auto e = hal_axis1_encoder_->read();
            if (e.data_valid && std::isfinite(e.position_deg)) {
                raw1 = applyAxis1Inversion(e.position_deg);
                have1 = true;
            }
        }
        if (hal_axis2_encoder_) {
            const auto e = hal_axis2_encoder_->read();
            if (e.data_valid && std::isfinite(e.position_deg)) {
                raw2 = applyAxis2Inversion(e.position_deg);
                have2 = true;
            }
        }

        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            home_offset_axis1_ = ho1;
            home_offset_axis2_ = ho2;
            homed_ = homed;
            if (have1 && have2) {
                axis1_position_ = raw1 + home_offset_axis1_;
                axis2_position_ = raw2 + home_offset_axis2_;
                raw_servo_axis1_position_ = axis1_position_;
                raw_servo_axis2_position_ = axis2_position_;
                axis1_target_ = axis1_position_;
                axis2_target_ = axis2_position_;
            }
        }

        if (have1 && have2) {
            MOUNT_LOG_INFO("Restored Home state: offset=({:.2f}°, {:.2f}°) homed={} → telescope=({:.2f}°, {:.2f}°)",
                           ho1, ho2, homed, raw1 + ho1, raw2 + ho2);
        } else {
            MOUNT_LOG_WARN("Restored Home offsets but could not read fresh encoder positions");
        }
        return true;
    }
    
    void setEnvironmentalParams(double temperature, double pressure, double humidity) {
        // Use dedicated env_mutex_ for environmental parameters to avoid
        // contention on state_mutex_ and ensure synchronization with
        // any code reading these values (e.g., saveState / loadState).
        {
            std::lock_guard<std::shared_mutex> lock(*env_mutex_);
            env_temperature_ = temperature;
            env_pressure_ = pressure;
            env_humidity_ = humidity;
        }
        // Forward to AstronomicalCalculations so refraction calculations
        // (applyAtmosphericRefraction) use the actual environmental conditions
        // rather than default values (15°C, 1013.25 hPa).
        if (astro_calc_) {
            astro_calc_->setEnvironmentalParams(temperature, pressure, humidity);
        }
    }

    bool setSiteLocation(double latitude, double longitude, double altitude) {
        if (!std::isfinite(latitude) || !std::isfinite(longitude) || !std::isfinite(altitude) ||
            latitude < -90.0 || latitude > 90.0 ||
            longitude < -180.0 || longitude > 180.0 ||
            altitude < -1000.0 || altitude > 100000.0) {
            MOUNT_LOG_ERROR("setSiteLocation: invalid coordinates lat={} lon={} alt={}",
                            latitude, longitude, altitude);
            return false;
        }

        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            config_.mount_config.latitude = latitude;
            config_.mount_config.longitude = longitude;
            config_.mount_config.altitude = altitude;

            // Persist the receiver-derived location so it survives a restart.
            if (!config_file_path_.empty()) {
                saveConfigToFile();
            }
        }

        // Coordinate conversions and refraction must use the new site.
        if (astro_calc_) {
            astro_calc_->setObserverLocation(latitude, longitude, altitude);
        }
        // The ephemeris tracker caches observer coordinates at construction.
        if (ephemeris_manager_) {
            ephemeris_manager_->setObserverLocation(latitude, longitude, altitude);
        }

        MOUNT_LOG_INFO("Site location updated from GPS: lat={:.6f}°, lon={:.6f}°, alt={:.1f} m",
                       latitude, longitude, altitude);
        return true;
    }

    ControllerConfig getConfiguration() const {
        return config_;
    }
    
    // ============================================
    // Low-level axis control (HAL-based manual axis control)
    // ============================================
    
    bool controlAxis(int axis_id, int mode, double target_position,
                     double target_velocity, double acceleration, bool relative) {
        if (axis_id < 0 || axis_id > 1) {
            MOUNT_LOG_ERROR("controlAxis: invalid axis_id={}", axis_id);
            return false;
        }
        try {
            if (!hal_axis1_motor_ || !hal_axis2_motor_) {
                MOUNT_LOG_ERROR("controlAxis: HAL motors not initialised (hal_axis1={}, hal_axis2={})",
                               static_cast<bool>(hal_axis1_motor_), static_cast<bool>(hal_axis2_motor_));
                return false;
            }
            auto motor = axis_id == 0 ? hal_axis1_motor_.get() : hal_axis2_motor_.get();

            if (motor->inErrorState()) {
                MOUNT_LOG_ERROR("controlAxis: motor {} is in error state: {}",
                               axis_id, motor->getErrorString());
                return false;
            }
            if (!motor->isEnabled()) {
                // Manual axis control (e.g. the web UI "control" tab) sends
                // ControlAxis without a preceding enable, and the drive may be
                // disabled after parking or a failed startup enable.  Re-enable
                // it automatically unless it is in an error state (checked above).
                MOUNT_LOG_INFO("controlAxis: motor {} is not enabled, enabling drive", axis_id);
                if (!motor->enable()) {
                    MOUNT_LOG_ERROR("controlAxis: motor {} enable failed (error_state={})",
                                   axis_id, motor->inErrorState());
                    return false;
                }
            }

            if (mode == 0) {  // POSITION_CONTROL
                bool ok = false;
                if (relative) {
                    // True relative move (CiA 402 bit6=1). Avoids depending on a
                    // freshly-read absolute position counter — with a large
                    // accumulated counter, "actual + delta" could otherwise
                    // unwind the drive many turns.
                    ok = motor->setPositionRelative(target_position, target_velocity, acceleration);
                } else {
                    ok = motor->setPosition(target_position, target_velocity, acceleration);
                }
                if (ok) {
                    axis_position_control_active_[axis_id] = true;
                }
                if (!ok) {
                    MOUNT_LOG_ERROR("controlAxis: motor {} setPosition(pos={:.2f}, vel={:.2f}) failed",
                                   axis_id, target_position, target_velocity);
                }
                return ok;
            } else {  // VELOCITY_CONTROL
                double final_velocity = target_velocity;
                if (relative) {
                    final_velocity = motor->getActualVelocity() + target_velocity;
                }
                // While tracking, the drive runs in position mode and the
                // tracking loop republishes position targets every update,
                // which overrides a velocity-mode command within ~50 ms.
                // PHD2's ASCOM RA calibration moves the axis with MoveAxis
                // (ControlAxis VELOCITY_CONTROL), so route the velocity
                // through the guide-rate mechanism instead: it executes at
                // the commanded rate and keeps the resulting displacement
                // (stopAxis clears it).  Without this the RA axis barely
                // moves and calibration fails with "star did not move enough".
                bool is_tracking = false;
                {
                    std::lock_guard<std::shared_mutex> state_lock(*state_mutex_);
                    is_tracking = (state_ == MountStatus::State::TRACKING);
                }
                if (is_tracking) {
                    std::unique_lock<std::shared_mutex> rate_lock(*rate_mutex_);
                    const double base_rate = (axis_id == 0) ? axis1_rate_ : axis2_rate_;
                    const double guide_rate = final_velocity - base_rate;
                    if (axis_id == 0) {
                        guide_rate_axis1_ = guide_rate;
                        guide_remaining_s_axis1_ = std::numeric_limits<double>::infinity();
                    } else {
                        guide_rate_axis2_ = guide_rate;
                        guide_remaining_s_axis2_ = std::numeric_limits<double>::infinity();
                    }
                    return true;
                }
                bool ok = motor->setVelocity(final_velocity, acceleration);
                if (ok) {
                    axis_velocity_control_active_[axis_id] = true;
                }
                if (!ok) {
                    MOUNT_LOG_ERROR("controlAxis: motor {} setVelocity(vel={:.2f}, accel={:.2f}) failed",
                                   axis_id, final_velocity, acceleration);
                }
                return ok;
            }
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("controlAxis exception: {}", e.what());
        }
        return false;
    }
    
    bool stopAxis(int axis_id, bool decelerate, double deceleration) {
        if (axis_id < 0 || axis_id > 1) return false;
        try {
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                auto motor = axis_id == 0 ? hal_axis1_motor_.get() : hal_axis2_motor_.get();
                bool ok = false;
                if (decelerate && std::abs(motor->getActualVelocity()) > 0.001) {
                    ok = motor->setVelocity(0.0, deceleration > 0 ? deceleration : 2.0);
                } else {
                    motor->stop();
                    ok = true;
                }
                // Immediately zero the cached actual rate so the UI (Status tab)
                // does not keep showing stale non-zero velocity from 0x606C,
                // which is documented as unreliable on some CANopen hardware.
                if (ok) {
                    if (axis_id == 0)
                        actual_axis1_rate_ = 0.0;
                    else
                        actual_axis2_rate_ = 0.0;
                    axis_velocity_control_active_[axis_id] = false;
                    axis_position_control_active_[axis_id] = false;
                    // Clear any guide-rate override started by ControlAxis
                    // VELOCITY_CONTROL while tracking.
                    {
                        std::unique_lock<std::shared_mutex> rate_lock(*rate_mutex_);
                        if (axis_id == 0) {
                            guide_rate_axis1_ = 0.0;
                            guide_remaining_s_axis1_ = 0.0;
                        } else {
                            guide_rate_axis2_ = 0.0;
                            guide_remaining_s_axis2_ = 0.0;
                        }
                    }
                }
                return ok;
            }
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("stopAxis failed: {}", e.what());
        }
        return false;
    }
    
    bool emergencyStop(int axis_id, bool reset_after) {
        if (axis_id < -1 || axis_id > 1) return false;
        // Halt the tracking io writer so it cannot re-emit the last command after
        // the drives are stopped (see the split tracking loop design).
        publishStop();
        try {
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                if (axis_id == -1) {
                    hal_axis1_motor_->emergencyStop();
                    hal_axis2_motor_->emergencyStop();
                    if (reset_after) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        hal_axis1_motor_->clearErrors();
                        hal_axis2_motor_->clearErrors();
                    }
                } else {
                    (axis_id == 0 ? hal_axis1_motor_ : hal_axis2_motor_)->emergencyStop();
                    if (reset_after) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        (axis_id == 0 ? hal_axis1_motor_ : hal_axis2_motor_)->clearErrors();
                    }
                }
                return true;
            }
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("emergencyStop failed: {}", e.what());
        }
        return false;
    }
    
    bool getAxisStatus(::astro_mount::AxisStatus& status) const {
        try {
            if (hal_axis1_motor_) {
                const int axis_id = 0;
                auto motor = hal_axis1_motor_.get();
                status.set_axis_id(axis_id);
                status.set_current_position(motor->getActualPosition());
                status.set_current_velocity(motor->getActualVelocity());
                status.set_target_position(status.current_position());
                status.set_moving(motor->isMoving());
                status.set_target_reached(motor->targetReached());
                status.set_error(motor->inErrorState());
                status.set_error_message(motor->getErrorString());
                return true;
            }
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("getAxisStatus failed: {}", e.what());
        }
        return false;
    }

    bool enableAxis(int axis_id) {
        if (axis_id < 0 || axis_id > 1) return false;
        try {
            auto motor = axis_id == 0 ? hal_axis1_motor_.get() : hal_axis2_motor_.get();
            if (!motor) return false;
            return motor->enable();
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("enableAxis({}) failed: {}", axis_id, e.what());
            return false;
        }
    }

    double getAxisVelocity(int axis_id) const {
        if (axis_id < 0 || axis_id > 1) return 0.0;
        try {
            auto motor = axis_id == 0 ? hal_axis1_motor_.get() : hal_axis2_motor_.get();
            if (!motor) return 0.0;
            return motor->getActualVelocity();
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("getAxisVelocity({}) failed: {}", axis_id, e.what());
            return 0.0;
        }
    }

    bool setAxisPid(int axis_id, int loop, double kp, double ki, double kd) {
        if (axis_id < 0 || axis_id > 1) return false;
        try {
            auto motor = axis_id == 0 ? hal_axis1_motor_.get() : hal_axis2_motor_.get();
            if (!motor) {
                MOUNT_LOG_WARN("setAxisPid(axis={}, loop={}): no motor available", axis_id, loop);
                return false;
            }
            bool ok = motor->writePidLoopRam(loop, kp, ki, kd);
            MOUNT_LOG_INFO("setAxisPid(axis={}, loop={}, Kp={}, Ki={}, Kd={}) -> {}",
                           axis_id, loop, kp, ki, kd, ok ? "OK" : "FAILED");
            return ok;
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("setAxisPid({}) failed: {}", axis_id, e.what());
            return false;
        }
    }
    
    bool setMountOrientation(const config::MountOrientation& orientation) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        if (!orientation.isValid()) {
            return false;
        }
        mount_orientation_ = orientation;
        return true;
    }
    
    config::MountOrientation getMountOrientation() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return mount_orientation_;
    }
    
    bool updateConfiguration(const ControllerConfig& config) {
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        config_ = config;
        applyTimeScalesConfig();

        // Apply the tracking CSV logger settings at runtime.
        configureTrackingCsvLogger();
        configureVelocityHistory();

        // Persist to disk if a config file path has been set
        if (!config_file_path_.empty()) {
            saveConfigToFile();
        }

        // ── Apply logging changes in real-time ──────────────────────────
        // Log level takes effect immediately without requiring a restart.
        {
            auto new_level = logging::Logger::levelFromString(config_.log_level);
            MOUNT_LOG_INFO("updateConfiguration: applying log level '{}' (enum={})",
                           config_.log_level, static_cast<int>(new_level));
            logging::Logger::setLevel(new_level);
            MOUNT_LOG_INFO("updateConfiguration: log level changed to '{}'",
                           config_.log_level);
            MOUNT_LOG_DEBUG("updateConfiguration: THIS IS A DEBUG-LEVEL TEST MESSAGE — "
                           "if you see this, DEBUG logging is working!");
        }

        // Console output toggling: set console sink level to OFF when disabled,
        // restore to current log level when enabled.
        {
            if (config_.log_console_output) {
                auto current_level = logging::Logger::getLevel();
                logging::Logger::setConsoleLevel(current_level);
            } else {
                logging::Logger::setConsoleLevel(logging::LogLevel::OFF);
            }
            MOUNT_LOG_INFO("updateConfiguration: console_output={}",
                           config_.log_console_output ? "true" : "false");
        }

        return true;
    }

    /**
     * @brief Serialize current config_ to the JSON config file.
     *
     * Loads the existing file to preserve fields not managed by ControllerConfig,
     * updates the managed fields, and writes back.
     */
    void saveConfigToFile() {
        try {
            json j;

            // Load existing file to preserve unmanaged sections
            std::ifstream in_file(config_file_path_);
            if (in_file.is_open()) {
                try {
                    j = json::parse(in_file);
                } catch (...) {
                    j = json::object();
                }
                in_file.close();
            }

            // Helper: only overwrite a JSON field if the new value is meaningful
            // (non-empty string, non-zero number).  This prevents partial gRPC
            // updates from zeroing out fields the UI did not touch.
            auto setIfStr = [&](const std::string& section, const std::string& key,
                                const std::string& val) {
                if (!val.empty()) {
                    if (!j.contains(section)) j[section] = json::object();
                    j[section][key] = val;
                }
            };
            auto setIfInt = [&](const std::string& section, const std::string& key,
                                int val) {
                if (val != 0) {
                    if (!j.contains(section)) j[section] = json::object();
                    j[section][key] = val;
                }
            };
            auto setIfDbl = [&](const std::string& section, const std::string& key,
                                double val) {
                if (val != 0.0) {
                    if (!j.contains(section)) j[section] = json::object();
                    j[section][key] = val;
                }
            };
            // Always-set helper (for booleans, sections that must be present)
            auto setAlways = [&](const std::string& section, const std::string& key,
                                 const json& val) {
                if (!j.contains(section)) j[section] = json::object();
                j[section][key] = val;
            };
            // Section-level helper: ensure section exists
            auto ensureSection = [&](const std::string& section) {
                if (!j.contains(section)) j[section] = json::object();
            };

            // ── logging ──────────────────────────────────────────────
            setIfStr("logging", "level", config_.log_level);
            setIfStr("logging", "directory", config_.log_directory);
            setAlways("logging", "console_output", config_.log_console_output);
            setIfInt("logging", "rotation_days", config_.log_rotation_days);
            setIfInt("logging", "max_file_size_mb", config_.log_max_file_size_mb);

            // ── network ──────────────────────────────────────────────
            setIfStr("network", "grpc_address", config_.grpc_address);
            setIfInt("network", "grpc_port", config_.grpc_port);
            setIfInt("network", "max_connections", config_.network_max_connections);
            setAlways("network", "enable_ssl", config_.network_enable_ssl);
            setIfStr("network", "ssl_cert_path", config_.network_ssl_cert_path);
            setIfStr("network", "ssl_key_path", config_.network_ssl_key_path);

            // ── mount ────────────────────────────────────────────────
            ensureSection("mount");
            auto& m = j["mount"];

            // Mount type — only write if not default (EQUATORIAL)
            if (config_.mount_config.mount_type != config::MountType::EQUATORIAL || !m.contains("type")) {
                switch (config_.mount_config.mount_type) {
                    case config::MountType::EQUATORIAL:  m["type"] = "equatorial"; break;
                    case config::MountType::ALT_AZ:      m["type"] = "alt_az";     break;
                    case config::MountType::CASUAL:      m["type"] = "casual";     break;
                    default:                     m["type"] = "equatorial"; break;
                }
            }

            // Location — always update (0.0 is a valid coordinate)
            if (config_.mount_config.latitude != 0.0 || !m.contains("latitude"))
                m["latitude"] = config_.mount_config.latitude;
            if (config_.mount_config.longitude != 0.0 || !m.contains("longitude"))
                m["longitude"] = config_.mount_config.longitude;
            if (config_.mount_config.altitude != 0.0 || !m.contains("altitude"))
                m["altitude"] = config_.mount_config.altitude;
            m["ignore_errors"] = config_.mount_config.ignore_errors;
            // DUT1 = UT1 - UTC is a meaningful value even when 0.0.
            m["dut1_seconds"] = config_.mount_config.dut1_seconds;

            // Physical / rate params — only update if non-zero
            // R5: mount_height/pier_west/pier_east now live in config_.mount_config
            if (config_.mount_config.mount_height != 0.0) m["mount_height"] = config_.mount_config.mount_height;
            if (config_.mount_config.pier_west != 0.0) m["pier_west"] = config_.mount_config.pier_west;
            if (config_.mount_config.pier_east != 0.0) m["pier_east"] = config_.mount_config.pier_east;
            if (config_.mount_config.default_temperature != 0.0) m["default_temperature"] = config_.mount_config.default_temperature;
            if (config_.mount_config.default_pressure != 0.0) m["default_pressure"] = config_.mount_config.default_pressure;
            if (config_.mount_config.default_humidity != 0.0) m["default_humidity"] = config_.mount_config.default_humidity;

            // Encoder booleans — always update
            m["use_encoders"] = config_.mount_config.use_encoders;
            m["encoders_absolute"] = config_.mount_config.encoders_absolute;
            if (config_.mount_config.encoder_resolution != 0.0) m["encoder_resolution"] = config_.mount_config.encoder_resolution;

            if (config_.mount_config.max_slew_rate != 0.0) m["max_slew_rate"] = config_.mount_config.max_slew_rate;
            if (config_.mount_config.max_tracking_rate != 0.0) m["max_tracking_rate"] = config_.mount_config.max_tracking_rate;
            m["tracking_log_enabled"] = config_.tracking_log_enabled;
            if (!config_.tracking_log_directory.empty()) {
                m["tracking_log_directory"] = config_.tracking_log_directory;
            }
            if (config_.tracking_log_interval_ms > 0) {
                m["tracking_log_interval_ms"] = config_.tracking_log_interval_ms;
            }
            if (config_.velocity_history_duration_minutes > 0) {
                m["velocity_history_duration_minutes"] = config_.velocity_history_duration_minutes;
            }
            if (config_.velocity_history_sample_interval_ms > 0) {
                m["velocity_history_sample_interval_ms"] = config_.velocity_history_sample_interval_ms;
            }
            if (config_.mount_config.slew_acceleration != 0.0) m["slew_acceleration"] = config_.mount_config.slew_acceleration;
            if (config_.mount_config.tracking_acceleration != 0.0) m["tracking_acceleration"] = config_.mount_config.tracking_acceleration;

            if (config_.mount_config.position_tolerance != 0.0) m["position_tolerance"] = config_.mount_config.position_tolerance;
            if (config_.mount_config.rate_tolerance != 0.0) m["rate_tolerance"] = config_.mount_config.rate_tolerance;

            // Meridian / limits booleans — always update
            m["meridian_flip_enabled"] = config_.safety_config.meridian_flip_enabled;
            m["meridian_flip_meridian_trigger_enabled"] =
                config_.safety_config.meridian_flip_meridian_trigger_enabled;
            if (config_.safety_config.meridian_flip_delay_minutes != 0.0) m["meridian_flip_delay_minutes"] = config_.safety_config.meridian_flip_delay_minutes;
            if (config_.safety_config.meridian_flip_hysteresis_degrees != 0.0) m["meridian_flip_hysteresis_degrees"] = config_.safety_config.meridian_flip_hysteresis_degrees;
            if (config_.safety_config.meridian_flip_timeout_seconds != 0.0) m["meridian_flip_timeout_seconds"] = config_.safety_config.meridian_flip_timeout_seconds;
            m["max_winding_axis1_degrees"] = config_.safety_config.max_winding_axis1_degrees;
            m["max_winding_axis2_degrees"] = config_.safety_config.max_winding_axis2_degrees;

            m["soft_limits_enabled"] = config_.safety_config.soft_limits_enabled;
            m["soft_limit_axis1_min"] = config_.safety_config.soft_limit_axis1_min;
            m["soft_limit_axis1_max"] = config_.safety_config.soft_limit_axis1_max;
            m["soft_limit_axis2_min"] = config_.safety_config.soft_limit_axis2_min;
            m["soft_limit_axis2_max"] = config_.safety_config.soft_limit_axis2_max;
            if (config_.safety_config.soft_limit_warning_degrees != 0.0) m["soft_limit_warning_degrees"] = config_.safety_config.soft_limit_warning_degrees;
            if (config_.safety_config.soft_limit_deceleration_degrees != 0.0) m["soft_limit_deceleration_degrees"] = config_.safety_config.soft_limit_deceleration_degrees;
            if (config_.safety_config.soft_limit_tracking_rate_factor != 0.0) m["soft_limit_tracking_rate_factor"] = config_.safety_config.soft_limit_tracking_rate_factor;

            m["park_position_axis1"] = config_.safety_config.park_position_axis1;
            m["park_position_axis2"] = config_.safety_config.park_position_axis2;
            m["enable_refraction_correction"] = config_.safety_config.enable_refraction_correction;
            m["equatorial_tracking_velocity_mode"] = config_.mount_config.equatorial_tracking_velocity_mode;
            
            // Orientation quaternion — always update
            m["orientation_quaternion"] = {
                config_.mount_config.mount_orientation.quaternion[0],
                config_.mount_config.mount_orientation.quaternion[1],
                config_.mount_config.mount_orientation.quaternion[2],
                config_.mount_config.mount_orientation.quaternion[3]
            };

            // ── axis_physical_parameters ─────────────────────────────
            if (!m.contains("axis_physical_parameters"))
                m["axis_physical_parameters"] = json::object();
            auto& app = m["axis_physical_parameters"];

            // Ha_axis — only update fields with explicit (non-zero) values
            if (!app.contains("ha_axis")) app["ha_axis"] = json::object();
            auto& ha = app["ha_axis"];
            if (config_.mount_config.ha_axis_params.position_counts_per_degree != 0.0) ha["position_counts_per_degree"] = config_.mount_config.ha_axis_params.position_counts_per_degree;
            if (config_.mount_config.ha_axis_params.velocity_counts_per_deg_s != 0.0) ha["velocity_counts_per_deg_s"] = config_.mount_config.ha_axis_params.velocity_counts_per_deg_s;
            if (config_.mount_config.ha_axis_params.encoder_resolution != 0.0) ha["encoder_resolution"] = config_.mount_config.ha_axis_params.encoder_resolution;
            if (config_.mount_config.ha_axis_params.encoder_counts_per_arcsec != 0.0) ha["encoder_counts_per_arcsec"] = config_.mount_config.ha_axis_params.encoder_counts_per_arcsec;
            if (config_.mount_config.ha_axis_params.encoder_quantization_error != 0.0) ha["encoder_quantization_error"] = config_.mount_config.ha_axis_params.encoder_quantization_error;
            if (config_.mount_config.ha_axis_params.gear_ratio != 0.0) ha["gear_ratio"] = config_.mount_config.ha_axis_params.gear_ratio;
            if (config_.mount_config.ha_axis_params.worm_ratio != 0.0) ha["worm_ratio"] = config_.mount_config.ha_axis_params.worm_ratio;
            if (config_.mount_config.ha_axis_params.worm_teeth != 0) ha["worm_teeth"] = config_.mount_config.ha_axis_params.worm_teeth;
            if (config_.mount_config.ha_axis_params.worm_wheel_teeth != 0) ha["worm_wheel_teeth"] = config_.mount_config.ha_axis_params.worm_wheel_teeth;
            if (config_.mount_config.ha_axis_params.cyclic_error_amplitude != 0.0) ha["cyclic_error_amplitude"] = config_.mount_config.ha_axis_params.cyclic_error_amplitude;
            if (config_.mount_config.ha_axis_params.cyclic_error_period != 0.0) ha["cyclic_error_period"] = config_.mount_config.ha_axis_params.cyclic_error_period;
            if (config_.mount_config.ha_axis_params.cyclic_error_amplitude != 0.0)
                ha["cyclic_harmonics"] = config_.mount_config.ha_axis_params.cyclic_harmonics;
            if (config_.mount_config.ha_axis_params.backlash != 0.0) ha["backlash"] = config_.mount_config.ha_axis_params.backlash;
            if (config_.mount_config.ha_axis_params.backlash_temp_coeff != 0.0) ha["backlash_temp_coeff"] = config_.mount_config.ha_axis_params.backlash_temp_coeff;
            if (config_.mount_config.ha_axis_params.axis_stiffness != 0.0) ha["axis_stiffness"] = config_.mount_config.ha_axis_params.axis_stiffness;
            if (config_.mount_config.ha_axis_params.torsional_compliance != 0.0) ha["torsional_compliance"] = config_.mount_config.ha_axis_params.torsional_compliance;
            if (config_.mount_config.ha_axis_params.expansion_coeff != 0.0) ha["expansion_coeff"] = config_.mount_config.ha_axis_params.expansion_coeff;
            if (config_.mount_config.ha_axis_params.temp_gear_error_coeff != 0.0) ha["temp_gear_error_coeff"] = config_.mount_config.ha_axis_params.temp_gear_error_coeff;
            if (config_.mount_config.ha_axis_params.calibration_temp != 0.0) ha["calibration_temp"] = config_.mount_config.ha_axis_params.calibration_temp;
            if (!config_.mount_config.ha_axis_params.calibration_table.empty())
                ha["calibration_table"] = config_.mount_config.ha_axis_params.calibration_table;

            // dec_axis
            if (!app.contains("dec_axis")) app["dec_axis"] = json::object();
            auto& dec = app["dec_axis"];
            if (config_.mount_config.dec_axis_params.position_counts_per_degree != 0.0) dec["position_counts_per_degree"] = config_.mount_config.dec_axis_params.position_counts_per_degree;
            if (config_.mount_config.dec_axis_params.velocity_counts_per_deg_s != 0.0) dec["velocity_counts_per_deg_s"] = config_.mount_config.dec_axis_params.velocity_counts_per_deg_s;
            if (config_.mount_config.dec_axis_params.encoder_resolution != 0.0) dec["encoder_resolution"] = config_.mount_config.dec_axis_params.encoder_resolution;
            if (config_.mount_config.dec_axis_params.encoder_counts_per_arcsec != 0.0) dec["encoder_counts_per_arcsec"] = config_.mount_config.dec_axis_params.encoder_counts_per_arcsec;
            if (config_.mount_config.dec_axis_params.encoder_quantization_error != 0.0) dec["encoder_quantization_error"] = config_.mount_config.dec_axis_params.encoder_quantization_error;
            if (config_.mount_config.dec_axis_params.gear_ratio != 0.0) dec["gear_ratio"] = config_.mount_config.dec_axis_params.gear_ratio;
            if (config_.mount_config.dec_axis_params.worm_ratio != 0.0) dec["worm_ratio"] = config_.mount_config.dec_axis_params.worm_ratio;
            if (config_.mount_config.dec_axis_params.worm_teeth != 0) dec["worm_teeth"] = config_.mount_config.dec_axis_params.worm_teeth;
            if (config_.mount_config.dec_axis_params.worm_wheel_teeth != 0) dec["worm_wheel_teeth"] = config_.mount_config.dec_axis_params.worm_wheel_teeth;
            if (config_.mount_config.dec_axis_params.cyclic_error_amplitude != 0.0) dec["cyclic_error_amplitude"] = config_.mount_config.dec_axis_params.cyclic_error_amplitude;
            if (config_.mount_config.dec_axis_params.cyclic_error_period != 0.0) dec["cyclic_error_period"] = config_.mount_config.dec_axis_params.cyclic_error_period;
            if (config_.mount_config.dec_axis_params.cyclic_error_amplitude != 0.0)
                dec["cyclic_harmonics"] = config_.mount_config.dec_axis_params.cyclic_harmonics;
            if (config_.mount_config.dec_axis_params.backlash != 0.0) dec["backlash"] = config_.mount_config.dec_axis_params.backlash;
            if (config_.mount_config.dec_axis_params.backlash_temp_coeff != 0.0) dec["backlash_temp_coeff"] = config_.mount_config.dec_axis_params.backlash_temp_coeff;
            if (config_.mount_config.dec_axis_params.axis_stiffness != 0.0) dec["axis_stiffness"] = config_.mount_config.dec_axis_params.axis_stiffness;
            if (config_.mount_config.dec_axis_params.torsional_compliance != 0.0) dec["torsional_compliance"] = config_.mount_config.dec_axis_params.torsional_compliance;
            if (config_.mount_config.dec_axis_params.expansion_coeff != 0.0) dec["expansion_coeff"] = config_.mount_config.dec_axis_params.expansion_coeff;
            if (config_.mount_config.dec_axis_params.temp_gear_error_coeff != 0.0) dec["temp_gear_error_coeff"] = config_.mount_config.dec_axis_params.temp_gear_error_coeff;
            if (config_.mount_config.dec_axis_params.calibration_temp != 0.0) dec["calibration_temp"] = config_.mount_config.dec_axis_params.calibration_temp;
            if (!config_.mount_config.dec_axis_params.calibration_table.empty())
                dec["calibration_table"] = config_.mount_config.dec_axis_params.calibration_table;

            // ── telescope ────────────────────────────────────────────
            if (config_.focal_length != 0.0) {
                ensureSection("telescope");
                j["telescope"]["focal_length"] = config_.focal_length;
            }
            if (config_.aperture != 0.0) {
                ensureSection("telescope");
                j["telescope"]["aperture"] = config_.aperture;
            }
            if (config_.tube_length != 0.0) {
                ensureSection("telescope");
                j["telescope"]["tube_length"] = config_.tube_length;
            }
            if (!config_.camera_model.empty()) {
                ensureSection("telescope");
                j["telescope"]["camera_model"] = config_.camera_model;
            }
            if (config_.pixel_size != 0.0) {
                ensureSection("telescope");
                j["telescope"]["pixel_size"] = config_.pixel_size;
            }
            if (config_.sensor_width != 0) {
                ensureSection("telescope");
                j["telescope"]["sensor_width"] = config_.sensor_width;
            }
            if (config_.sensor_height != 0) {
                ensureSection("telescope");
                j["telescope"]["sensor_height"] = config_.sensor_height;
            }

            // ── guider ───────────────────────────────────────────────
            ensureSection("guider");
            j["guider"]["enabled"] = config_.tracking_config.enable_guider;
            if (config_.tracking_config.guider_max_correction != 0.0)
                j["guider"]["max_correction"] = config_.tracking_config.guider_max_correction;
            if (config_.tracking_config.guider_aggression != 0.0)
                j["guider"]["aggression"] = config_.tracking_config.guider_aggression;

            // ── kalman ───────────────────────────────────────────────
            if (config_.mount_config.process_noise != 0.0) {
                ensureSection("kalman");
                j["kalman"]["process_noise"] = config_.mount_config.process_noise;
            }
            if (config_.mount_config.measurement_noise != 0.0) {
                ensureSection("kalman");
                j["kalman"]["measurement_noise"] = config_.mount_config.measurement_noise;
            }

            // ── lx200 ──────────────────────────────────────────────
            if (!config_.lx200_port.empty() || config_.lx200_enabled) {
                ensureSection("lx200");
                j["lx200"]["enabled"] = config_.lx200_enabled;
                j["lx200"]["port"] = config_.lx200_port;
                j["lx200"]["baud_rate"] = config_.lx200_baud_rate;
            }

            // ── hal (gamepad, PID, safety) ─────────────────────────
            // Serialize the HAL config (which includes gamepad, PID, safety)
            // using its built-in JSON serializer.
            j["hal"] = hal_config_.toJson();

            // ── tpoint ───────────────────────────────────────────────
            if (config_.calibration_config.tpoint_enabled_terms != 0) {
                ensureSection("tpoint");
                j["tpoint"]["enabled_terms"] = config_.calibration_config.tpoint_enabled_terms;
            }

            // ── calibration (auto-bootstrap orchestration options) ──
            ensureSection("calibration");
            j["calibration"]["auto_track_after_slew"] = config_.calibration_config.auto_track_after_slew;
            j["calibration"]["auto_track_after_calibration"] = config_.calibration_config.auto_track_after_calibration;

            // ── Backup existing file before overwriting ────────────
            if (std::filesystem::exists(config_file_path_)) {
                auto now = std::chrono::system_clock::now();
                auto time_t_now = std::chrono::system_clock::to_time_t(now);
                std::tm tm_now;
                localtime_r(&time_t_now, &tm_now);
                char ts_buf[32];
                std::strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%d_%H-%M-%S", &tm_now);
                // Backup format: {stem}_{timestamp}{ext}
                // Backups are kept in the config root's `backup/` subdirectory so
                // that module directories contain only current config files.
                // e.g. config/mount/default.json -> config/backup/default_2026-06-14_10-05-08.json
                std::filesystem::path cfg_path(config_file_path_);
                std::filesystem::path backup_dir =
                    cfg_path.parent_path().parent_path() / "backup";
                std::error_code ec;
                std::filesystem::create_directories(backup_dir, ec);
                std::string backup_path = (backup_dir /
                    (cfg_path.stem().string() + "_" + ts_buf + cfg_path.extension().string())).string();
                try {
                    std::filesystem::copy_file(config_file_path_, backup_path,
                                  std::filesystem::copy_options::overwrite_existing);
                    MOUNT_LOG_INFO("Config backup created: {}", backup_path);
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("Failed to create config backup {}: {}", backup_path, e.what());
                }
            }

            // ── Write to file ────────────────────────────────────────
            std::ofstream out_file(config_file_path_);
            if (out_file.is_open()) {
                out_file << j.dump(4);
                out_file.close();
                MOUNT_LOG_INFO("Configuration saved to {}", config_file_path_);
            } else {
                MOUNT_LOG_ERROR("Failed to open config file for writing: {}", config_file_path_);
            }
        } catch (const std::exception& e) {
            MOUNT_LOG_ERROR("Failed to save configuration to {}: {}", config_file_path_, e.what());
        }
    }
    
    // Ephemeris tracking methods
    bool uploadEphemeris(const std::string& object_id,
                        const std::string& object_name,
                        const std::string& object_type,
                        const std::vector<std::tuple<std::chrono::system_clock::time_point,
                                                      double, double, double, double>>& points,
                        int interpolation_order = 3) {
        // Convert points to proto format
        ::astro_mount::EphemerisData ephemeris_data;
        ephemeris_data.set_object_id(object_id);
        ephemeris_data.set_object_name(object_name);
        ephemeris_data.set_object_type(object_type);
        ephemeris_data.set_interpolation_order(interpolation_order);
        
        for (const auto& point : points) {
            auto [timestamp, ra, dec, ra_rate, dec_rate] = point;
            auto* ep_point = ephemeris_data.add_points();
            auto* ts = ep_point->mutable_timestamp();
            ts->set_seconds(std::chrono::duration_cast<std::chrono::seconds>(
                timestamp.time_since_epoch()).count());
            ts->set_nanos(0);
            ep_point->set_ra(ra);
            ep_point->set_dec(dec);
            ep_point->set_ra_rate(ra_rate);
            ep_point->set_dec_rate(dec_rate);
        }
        
        if (!ephemeris_manager_) {
            ephemeris_manager_ = std::make_unique<models::EphemerisTrackerManager>();
            ephemeris_manager_->setObserverLocation(config_.mount_config.latitude, config_.mount_config.longitude, config_.mount_config.altitude);
        }
        
        return ephemeris_manager_->uploadEphemeris(ephemeris_data);
    }
    
    std::string startEphemerisTracking(
        const std::string& object_id,
        const std::chrono::system_clock::time_point& start_time,
        double lead_time_seconds = 30.0,
        bool wait_at_start = true,
        bool enable_prediction = false,
        double prediction_interval_hours = 1.0,
        const std::string& tracking_mode = "continuous",
        double custom_rate_ra = 0.0,
        double custom_rate_dec = 0.0) {
        
        if (!ephemeris_manager_) {
            return "";
        }
        
        models::EphemerisTracker::TrackingConfig config;
        config.lead_time_seconds = lead_time_seconds;
        config.wait_at_start = wait_at_start;
        config.enable_prediction = enable_prediction;
        config.prediction_interval_hours = prediction_interval_hours;
        config.tracking_mode = tracking_mode;
        config.custom_rate_ra = custom_rate_ra;
        config.custom_rate_dec = custom_rate_dec;
        
        return ephemeris_manager_->startTracking(object_id, start_time, config);
    }
    
    std::string startEphemerisTrackingWithData(
        const std::string& object_id,
        const std::string& object_name,
        const std::string& object_type,
        const std::vector<std::tuple<std::chrono::system_clock::time_point,
                                      double, double, double, double>>& points,
        const std::chrono::system_clock::time_point& start_time,
        double lead_time_seconds = 30.0,
        int interpolation_order = 3,
        const std::string& tracking_mode = "continuous") {
        
        // Upload ephemeris first
        if (!uploadEphemeris(object_id, object_name, object_type, points, interpolation_order)) {
            return "";
        }
        
        // Tag the telemetry log with the ephemeris object name.
        setTrackingLogObject(object_id, object_name.empty() ? object_id : object_name);

        // Start tracking
        return startEphemerisTracking(object_id, start_time, lead_time_seconds,
                                     true, false, 1.0, tracking_mode, 0.0, 0.0);
    }
    
    bool stopEphemerisTracking(const std::string& tracker_id) {
        if (!ephemeris_manager_) {
            return false;
        }
        return ephemeris_manager_->stopTracking(tracker_id);
    }
    
    ::astro_mount::EphemerisTrackStatus getEphemerisTrackStatus(
        const std::string& tracker_id) const {
        if (!ephemeris_manager_) {
            return ::astro_mount::EphemerisTrackStatus();
        }
        auto tracker = ephemeris_manager_->getTracker(tracker_id);
        if (!tracker) {
            return ::astro_mount::EphemerisTrackStatus();
        }
        return tracker->getStatus();
    }
    
    std::vector<std::string> getActiveEphemerisTrackers() const {
        if (!ephemeris_manager_) {
            return {};
        }
        auto trackers = ephemeris_manager_->getActiveTrackers();
        std::vector<std::string> ids;
        for (const auto& [id, _] : trackers) {
            ids.push_back(id);
        }
        return ids;
    }
    
    void clearEphemerisCache() {
        if (ephemeris_manager_) {
            ephemeris_manager_->clearCache();
        }
    }
    
    ::astro_mount::EphemerisMetrics getEphemerisMetrics() const {
        if (!ephemeris_manager_) {
            return ::astro_mount::EphemerisMetrics();
        }
        return ephemeris_manager_->getMetrics();
    }
    
    /**
     * @brief Home mount — set internal reference position.
     *
     * Stops any active motion, then sets axis1_position_ / axis2_position_
     * to the given telescope coordinates (converted to servo degrees via
     * gear_ratio).  This establishes a correct coordinate reference without
     * physically moving the drives — the user must first point the mount at
     * a known object.
     *
     * After homing, tracking uses relative rate integration (pos += rate * dt),
     * so subsequent tracking positions will be correct regardless of the
     * CANopen absolute encoder offset.  Limit evaluation also uses the
     * corrected telescope position.
     */
    bool home(const ::astro_mount::MountHomingRequest& request) {
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
        
        // Only allow homing from IDLE or ERROR state
        if (state_ != MountStatus::State::IDLE &&
            state_ != MountStatus::State::ERROR) {
            MOUNT_LOG_WARN("home() rejected: mount is not IDLE/ERROR (state={})",
                     static_cast<int>(state_));
            return false;
        }
        
        // Stop any active motion
        tracking_active_ = false;
        meridian_flip_pending_ = false;
        meridian_flip_in_progress_ = false;
        
        // Convert telescope degrees → servo degrees
        const double ha_gear = haGear();
        const double dec_gear = decGear();

        // Resolve the desired TELESCOPE coordinates from one of three sources
        // (highest precedence first):
        //   1. an object position (ra_hours/dec_degrees; object_query is resolved
        //      to these fields in the gRPC layer),
        //   2. explicit axis1/axis2 telescope coordinates (legacy behaviour),
        //   3. a type-appropriate reference preset when neither is supplied.
        double desired1_tel = 0.0;
        double desired2_tel = 0.0;
        std::string home_source = "explicit axes";

        auto wrap360 = [](double angle) {
            angle = std::fmod(angle, 360.0);
            if (angle > 180.0) angle -= 360.0;
            else if (angle <= -180.0) angle += 360.0;
            return angle;
        };

        const bool has_ra = request.has_ra_hours();
        const bool has_dec = request.has_dec_degrees();
        const bool has_object_position = has_ra || has_dec;
        const bool has_explicit_axes = request.has_axis1() || request.has_axis2();

        if (has_object_position) {
            if (!has_ra || !has_dec) {
                MOUNT_LOG_ERROR("home() rejected: object position requires both "
                                "ra_hours and dec_degrees");
                return false;
            }
            const double ra_hours = request.ra_hours();
            const double dec_deg = request.dec_degrees();
            if (!std::isfinite(ra_hours) || !std::isfinite(dec_deg) ||
                dec_deg < -90.0 || dec_deg > 90.0) {
                MOUNT_LOG_ERROR("home() rejected: invalid object position "
                                "RA={:.6f}h Dec={:.4f}°", ra_hours, dec_deg);
                return false;
            }
            const std::string obj_label =
                request.object_name().empty() ? std::string("<unnamed>") : request.object_name();

            if (config_.mount_config.mount_type == config::MountType::EQUATORIAL ||
                config_.mount_config.mount_type == config::MountType::UNKNOWN) {
                const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                const double lst = core::AstronomicalCalculations::calculateLST(
                    jd, config_.mount_config.longitude);
                double ha_hours = lst - ra_hours;
                while (ha_hours > 12.0) ha_hours -= 24.0;
                while (ha_hours < -12.0) ha_hours += 24.0;
                const double ha_sky_deg = ha_hours * 15.0;
                // Keep the multi-turn winding window: choose the HA equivalent
                // closest to the current telescope HA coordinate.
                const double cur_ha_tel = axis1_position_ / ha_gear;
                const double anchored_ha = cur_ha_tel + wrap360(ha_sky_deg - cur_ha_tel);
                // P2-11: when the anchored coordinate would sit beyond the winding
                // budget, re-home to the in-limit equivalent with the smallest
                // |winding| instead (same rule as slew/startTracking).
                const double max_w =
                    (config_.safety_config.max_winding_axis1_degrees > 0.0)
                        ? config_.safety_config.max_winding_axis1_degrees : 180.0;
                desired1_tel = config_.safety_config.soft_limits_enabled
                    ? preferLowWindingEquivalent(
                          anchored_ha, cur_ha_tel, 360.0,
                          config_.safety_config.soft_limit_axis1_min,
                          config_.safety_config.soft_limit_axis1_max, max_w)
                    : anchored_ha;
                if (std::abs(desired1_tel - anchored_ha) > 1e-6) {
                    MOUNT_LOG_INFO("home(): anchored HA {:.2f}° exceeds the winding budget "
                                   "{:.1f}° — using low-winding equivalent {:.2f}°",
                                   anchored_ha, max_w, desired1_tel);
                }
                // Resolve the Dec equivalent nearest the current axis2 reading.
                desired2_tel = resolveDecTarget(dec_deg, axis2_position_ / dec_gear);
                home_source = "EQUATORIAL object '" + obj_label + "'";
                MOUNT_LOG_INFO("home(): EQUATORIAL object '{}' RA={:.6f}h Dec={:.4f}° "
                               "→ HA={:.4f}h ({:.2f}°) Dec={:.2f}°",
                               obj_label, ra_hours, dec_deg, ha_hours,
                               desired1_tel, desired2_tel);
            } else if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
                const double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                if (!astro_calc_) {
                    MOUNT_LOG_ERROR("home() rejected: astronomical calculator unavailable");
                    return false;
                }
                auto [alt_deg, az_deg] = astro_calc_->equatorialToHorizontal(
                    ra_hours, dec_deg, jd, false);
                if (!std::isfinite(alt_deg) || !std::isfinite(az_deg)) {
                    MOUNT_LOG_ERROR("home() rejected: object position conversion returned "
                                    "non-finite alt/az");
                    return false;
                }
                desired1_tel = alt_deg;
                const double cur_az_tel = axis2_position_ / dec_gear;
                desired2_tel = cur_az_tel + wrap360(az_deg - cur_az_tel);
                home_source = "ALT_AZ object '" + obj_label + "'";
                MOUNT_LOG_INFO("home(): ALT_AZ object '{}' RA={:.6f}h Dec={:.4f}° "
                               "→ alt={:.2f}° az={:.2f}°",
                               obj_label, ra_hours, dec_deg, desired1_tel, desired2_tel);
            } else {  // CASUAL
                // For a randomly oriented mount the orientation quaternion is
                // unknown before calibration; one object cannot determine it.
                // Treat the supplied object as the ARBITRARY ZERO of the mount
                // frame: the current physical pose becomes axis1=0°, axis2=0°.
                desired1_tel = 0.0;
                desired2_tel = 0.0;
                home_source = "CASUAL arbitrary zero (object '" + obj_label + "')";
                MOUNT_LOG_INFO("home(): CASUAL object '{}' RA={:.6f}h Dec={:.4f}° "
                               "taken as the arbitrary mount-frame zero "
                               "(current pose → axis1=0°, axis2=0°)",
                               obj_label, ra_hours, dec_deg);
            }
        } else if (has_explicit_axes) {
            desired1_tel = request.axis1();
            desired2_tel = request.axis2();
        } else {
            // No object and no explicit axes: use the mount-type reference
            // preset (optionally selected by request.reference()).
            const auto ref = request.reference();
            switch (config_.mount_config.mount_type) {
                case config::MountType::EQUATORIAL:
                case config::MountType::UNKNOWN:
                    if (ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_SOUTH_POLE) {
                        desired1_tel = 0.0;
                        desired2_tel = -90.0;
                        home_source = "EQUATORIAL reference: south celestial pole";
                    } else if (ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_AUTO ||
                               ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_NORTH_POLE) {
                        desired1_tel = 0.0;
                        desired2_tel = 90.0;
                        home_source = "EQUATORIAL reference: north celestial pole";
                    } else {
                        MOUNT_LOG_ERROR("home() rejected: reference {} is not valid for "
                                        "EQUATORIAL mount", static_cast<int>(ref));
                        return false;
                    }
                    break;
                case config::MountType::ALT_AZ:
                    if (ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_WEST) {
                        desired1_tel = 0.0;    // western horizon
                        desired2_tel = 270.0;
                        home_source = "ALT_AZ reference: west horizon";
                    } else if (ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_AUTO ||
                               ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_ZENITH) {
                        desired1_tel = 90.0;   // zenith (azimuth arbitrary → west)
                        desired2_tel = 270.0;
                        home_source = "ALT_AZ reference: zenith/west";
                    } else {
                        MOUNT_LOG_ERROR("home() rejected: reference {} is not valid for "
                                        "ALT_AZ mount", static_cast<int>(ref));
                        return false;
                    }
                    break;
                case config::MountType::CASUAL:
                    if (ref == ::astro_mount::MountHomingRequest::HOME_REFERENCE_AUTO) {
                        // Arbitrary zero: current pose is axis1=0°, axis2=0°.
                        desired1_tel = 0.0;
                        desired2_tel = 0.0;
                        home_source = "CASUAL arbitrary zero (current pose)";
                    } else {
                        MOUNT_LOG_ERROR("home() rejected: reference {} is not valid for "
                                        "CASUAL mount — supply an object (arbitrary zero) "
                                        "or omit reference for AUTO", static_cast<int>(ref));
                        return false;
                    }
                    break;
                default:
                    break;
            }
        }

        if (!std::isfinite(desired1_tel) || !std::isfinite(desired2_tel)) {
            MOUNT_LOG_ERROR("home() rejected: non-finite axis positions");
            return false;
        }

        double new_axis1 = desired1_tel * ha_gear;
        double new_axis2 = desired2_tel * dec_gear;
        if (!std::isfinite(new_axis1) || !std::isfinite(new_axis2)) {
            MOUNT_LOG_ERROR("home() rejected: non-finite servo positions");
            return false;
        }
        
        // Read the current drive position from the motor's live PDO cache — the
        // SAME source the tracking loop uses as its physical reference (ref1).
        // The separate encoder reader is not wired on this hardware (it returns
        // 0.0), and zeroPosition() does not reliably reset the 0x6064 position
        // feedback, so computing the offset from anything else makes the home
        // offset inconsistent with the tracking loop and leaves a multi-degree
        // residual on the first tracking update.
        //
        // We deliberately do NOT zero the drive counter here: the offset is
        // computed from the true counter, and maybeRewindDriveCounters() keeps
        // the counter inside its multi-turn window during normal operation.
        double actual1 = 0.0, actual2 = 0.0;
        bool have1 = false, have2 = false;
        if (hal_axis1_motor_) {
            actual1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
            have1 = std::isfinite(actual1);
        }
        if (hal_axis2_motor_) {
            actual2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
            have2 = std::isfinite(actual2);
        }
        if (!have1 || !have2) {
            MOUNT_LOG_ERROR("home() rejected: could not read drive positions "
                            "(axis1={}, axis2={})", have1, have2);
            return false;
        }

        // Reject a STALE zero read.  getActualPosition() returns the cached PDO
        // value, which is 0.0 until the HAL monitor refreshes it after startup.
        // A home() that lands before the first refresh would compute offset1=0 /
        // offset2=32400 from a bogus zero, and the next slew/track then leaves a
        // multi-degree Dec residual that trips the desync stop ("Dec-axis position
        // desync" → ERROR → auto-cleared to IDLE).  If the controller already
        // tracks a non-zero raw drive position, a fresh 0.0 read is stale, not
        // the true counter.
        {
            const bool zero_read =
                std::abs(actual1) < 0.001 && std::abs(actual2) < 0.001;
            const bool known_nonzero =
                std::abs(raw_servo_axis1_position_) > 0.001 ||
                std::abs(raw_servo_axis2_position_) > 0.001;
            if (zero_read && known_nonzero && !halPositionIsAuthoritative()) {
                MOUNT_LOG_ERROR("home() rejected: drive position read returned "
                                "(0, 0) while the controller tracks a non-zero raw "
                                "position (axis1={:.2f}°, axis2={:.2f}°) — the drive "
                                "PDO cache is stale; retry Home once the position "
                                "read refreshes.",
                                raw_servo_axis1_position_, raw_servo_axis2_position_);
                return false;
            }
        }

        home_offset_axis1_ = new_axis1 - actual1;
        home_offset_axis2_ = new_axis2 - actual2;

        MOUNT_LOG_INFO("Home: actual1={:.2f}° actual2={:.2f}° | "
                       "desired1={:.2f}° desired2={:.2f}° | offset1={:.2f}° offset2={:.2f}°",
                       actual1, actual2, new_axis1, new_axis2,
                       home_offset_axis1_, home_offset_axis2_);

        axis1_position_ = new_axis1;
        axis2_position_ = new_axis2;
        axis1_target_ = new_axis1;
        axis2_target_ = new_axis2;
        raw_servo_axis1_position_ = new_axis1;
        raw_servo_axis2_position_ = new_axis2;
        
        // Zero rates
        {
            std::lock_guard<std::shared_mutex> rate_lock(*rate_mutex_);
            axis1_rate_ = 0.0;
            axis2_rate_ = 0.0;
        }
        
        // Clear any error state
        if (state_ == MountStatus::State::ERROR) {
            state_ = MountStatus::State::IDLE;
            error_message_.clear();
        }
        
        // Re-initialize Kalman filter with new reference position
        if (position_kf_) {
            position_kf_->init(axis1_position_, axis2_position_,
                               config_.mount_config.process_noise, config_.mount_config.measurement_noise);
        }
        
        // Reset meridian flip tracking
        meridian_flipped_ = false;
        pier_side_ = 1;
        time_to_meridian_ = 24.0;
        
        homed_ = true;
        MOUNT_LOG_INFO("Mount homed ({}): axis1={:.4f}° axis2={:.4f}° (telescope) | "
                 "servo axis1={:.2f}° axis2={:.2f}° | "
                 "offset axis1={:.2f}° axis2={:.2f}°",
                 home_source, desired1_tel, desired2_tel,
                 axis1_position_, axis2_position_,
                 home_offset_axis1_, home_offset_axis2_);

        return true;
    }

    // ============================================
    // Sync — re-anchor the telescope frame to a known celestial position
    // ============================================

    bool syncToEquatorial(double ra_hours, double dec_deg) {
        cancelAutoRestart(/*wait_for_in_flight=*/true);
        // Reject invalid input early.
        if (!std::isfinite(ra_hours) || !std::isfinite(dec_deg)) return false;
        if (dec_deg < -90.0 || dec_deg > 90.0) return false;

        std::lock_guard<std::shared_mutex> lock(*state_mutex_);

        // Only allow syncing while stationary — otherwise the "known" position
        // is stale by the time we read the drive.
        if (state_ == MountStatus::State::SLEWING ||
            state_ == MountStatus::State::PARKING ||
            state_ == MountStatus::State::TRACKING ||
            state_ == MountStatus::State::MERIDIAN_FLIP) {
            MOUNT_LOG_WARN("syncToEquatorial rejected: mount is moving (state={})",
                           static_cast<int>(state_));
            return false;
        }

        // Only EQUATORIAL mounts carry the frame in HA/Dec + home_offset.
        // CASUAL/ALT_AZ use the orientation quaternion (handled by the
        // bootstrap/TPoint calibration paths, not by a per-axis home offset).
        if (config_.mount_config.mount_type != config::MountType::EQUATORIAL) {
            MOUNT_LOG_WARN("syncToEquatorial: only EQUATORIAL mounts re-anchor home_offset");
            return false;
        }

        const double ha_gear = haGear();
        const double dec_gear = decGear();

        // Desired servo position for the KNOWN celestial position.
        double jd = core::AstronomicalCalculations::getCurrentJulianDate();
        double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
        double ha_hours = lst - ra_hours;
        while (ha_hours > 12.0) ha_hours -= 24.0;
        while (ha_hours < -12.0) ha_hours += 24.0;
        const double desired1 = ha_hours * 15.0 * ha_gear;
        const double desired2 = dec_deg * dec_gear;

        // Actual physical drive position (the raw counter, multi-turn aware).
        double actual1 = 0.0, actual2 = 0.0;
        bool have1 = false, have2 = false;
        if (hal_axis1_motor_) {
            try {
                actual1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                have1 = std::isfinite(actual1);
            } catch (const std::exception&) {}
        }
        if (hal_axis2_motor_) {
            try {
                actual2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                have2 = std::isfinite(actual2);
            } catch (const std::exception&) {}
        }
        if (!have1 || !have2) {
            MOUNT_LOG_ERROR("syncToEquatorial rejected: could not read drive positions "
                            "(axis1_ok={} axis2_ok={})", have1, have2);
            return false;
        }

        // Re-anchor: home_offset = desired − actual.  The astronomical frame is
        // mapped to the physical frame at this instant; from now on the target
        // advances by the astronomical delta only.
        home_offset_axis1_ = desired1 - actual1;
        home_offset_axis2_ = desired2 - actual2;
        axis1_position_ = desired1;
        axis2_position_ = desired2;
        axis1_target_ = desired1;
        axis2_target_ = desired2;
        raw_servo_axis1_position_ = desired1;
        raw_servo_axis2_position_ = desired2;
        homed_ = true;

        MOUNT_LOG_INFO("Sync: RA={:.6f}h Dec={:.4f}° → HA={:.4f}h | "
                       "actual1={:.2f}° actual2={:.2f}° | offset1={:.2f}° offset2={:.2f}°",
                       ra_hours, dec_deg, ha_hours,
                       actual1, actual2, home_offset_axis1_, home_offset_axis2_);
        return true;
    }

    // ============================================
    // HAL Configuration & Status API
    // ============================================
    
    bool getHALConfig(::astro_mount::HALConfig& config) const {
        // Always return the stored HAL configuration, even when no
        // live HAL interface is active (e.g. during simulated/test runs).
        // The UI needs this data to populate the Settings → HAL panel.
        // Convert internal hal::HALConfig to proto HALConfig
        switch (hal_config_.type) {
            case hal::HALType::SIMULATED:
                config.set_type(::astro_mount::HAL_SIMULATED);
                break;
            case hal::HALType::SERIAL:
                config.set_type(::astro_mount::HAL_SERIAL);
                break;
            case hal::HALType::ETHERNET:
                config.set_type(::astro_mount::HAL_ETHERNET);
                break;
            case hal::HALType::CUSTOM:
                config.set_type(::astro_mount::HAL_CUSTOM);
                break;
        }
        config.set_name(hal_config_.name);
        
        // Simulated config
        auto* sim = config.mutable_simulated();
        sim->set_enable_simulation(hal_config_.simulated.enable_simulation);
        sim->set_simulation_update_rate(hal_config_.simulated.simulation_update_rate);
        sim->set_position_noise_stddev(hal_config_.simulated.position_noise_stddev);
        sim->set_velocity_noise_stddev(hal_config_.simulated.velocity_noise_stddev);
        sim->set_simulate_errors(hal_config_.simulated.simulate_errors);
        sim->set_error_probability(hal_config_.simulated.error_probability);
        
        // Serial config
        auto* ser = config.mutable_serial();
        ser->set_port(hal_config_.serial.port);
        ser->set_baud_rate(hal_config_.serial.baud_rate);
        ser->set_protocol(hal_config_.serial.protocol);
        ser->set_data_bits(hal_config_.serial.data_bits);
        ser->set_stop_bits(hal_config_.serial.stop_bits);
        ser->set_parity(hal_config_.serial.parity);
        ser->set_timeout_ms(hal_config_.serial.timeout_ms);
        
        // Ethernet config
        auto* eth = config.mutable_ethernet();
        eth->set_ip_address(hal_config_.ethernet.ip_address);
        eth->set_port(hal_config_.ethernet.port);
        eth->set_protocol(hal_config_.ethernet.protocol);
        eth->set_timeout_ms(hal_config_.ethernet.timeout_ms);
        eth->set_retry_count(hal_config_.ethernet.retry_count);
        
        // Axis configs
        for (const auto& axis : hal_config_.axes) {
            auto* proto_axis = config.add_axes();
            proto_axis->set_id(axis.id);
            proto_axis->set_name(axis.name);
            proto_axis->set_invert_direction(axis.invert_direction);
            // Axis-level safety limits
            proto_axis->mutable_safety_limits()->set_min_position(axis.safety_limits.min_position);
            proto_axis->mutable_safety_limits()->set_max_position(axis.safety_limits.max_position);
            proto_axis->mutable_safety_limits()->set_max_velocity(axis.safety_limits.max_velocity);
            proto_axis->mutable_safety_limits()->set_max_acceleration(axis.safety_limits.max_acceleration);
            proto_axis->mutable_safety_limits()->set_max_current(axis.safety_limits.max_current);
            proto_axis->mutable_safety_limits()->set_max_temperature(axis.safety_limits.max_temperature);
        }
        
        // PID params
        config.mutable_pid_params()->set_kp(hal_config_.pid_params.kp);
        config.mutable_pid_params()->set_ki(hal_config_.pid_params.ki);
        config.mutable_pid_params()->set_kd(hal_config_.pid_params.kd);
        config.mutable_pid_params()->set_integral_limit(hal_config_.pid_params.integral_limit);
        config.mutable_pid_params()->set_output_limit(hal_config_.pid_params.output_limit);
        config.mutable_pid_params()->set_anti_windup_gain(hal_config_.pid_params.anti_windup_gain);
        config.mutable_pid_params()->set_enable_anti_windup(hal_config_.pid_params.enable_anti_windup);
        
        // Safety config
        config.mutable_safety()->set_enable_limits(hal_config_.safety.enable_limits);
        config.mutable_safety()->set_enable_emergency_stop(hal_config_.safety.enable_emergency_stop);
        config.mutable_safety()->set_emergency_stop_timeout_ms(hal_config_.safety.emergency_stop_timeout_ms);
        config.mutable_safety()->set_enable_temperature_monitoring(hal_config_.safety.enable_temperature_monitoring);
        config.mutable_safety()->set_enable_current_monitoring(hal_config_.safety.enable_current_monitoring);
        config.mutable_safety()->set_enable_voltage_monitoring(hal_config_.safety.enable_voltage_monitoring);
        config.mutable_safety()->set_min_voltage(hal_config_.safety.min_voltage);
        config.mutable_safety()->set_max_voltage(hal_config_.safety.max_voltage);
        config.mutable_safety()->set_monitoring_rate(hal_config_.safety.monitoring_rate);
        
        // Gamepad config
        auto* gp = config.mutable_gamepad();
        gp->set_device_path(hal_config_.gamepad.device_path);
        gp->set_dead_zone(hal_config_.gamepad.deadzone);
        gp->set_sensitivity(hal_config_.gamepad.sensitivity);
        gp->set_read_frequency(hal_config_.gamepad.update_rate_hz);
        gp->set_autostart(hal_config_.gamepad.autostart);
        gp->set_gamepad_mode(static_cast<::astro_mount::GamepadMode>(hal_config_.gamepad.gamepad_mode));
        
        // MF7025v2 debug/tracing flags
        config.set_can_trace(hal_config_.mf7025v2.can_trace);
        config.set_can_trace_read_state(hal_config_.mf7025v2.can_trace_read_state);

        // MF7025v2 full config (CAN interface, bitrate, timeouts, scaling)
        auto* mf7 = config.mutable_mf7025v2();
        mf7->set_can_interface(hal_config_.mf7025v2.can_interface);
        mf7->set_bitrate(hal_config_.mf7025v2.bitrate);
        mf7->set_sdo_timeout_ms(hal_config_.mf7025v2.sdo_timeout_ms);
        mf7->set_position_units_per_degree(hal_config_.mf7025v2.position_units_per_degree);
        mf7->set_velocity_units_per_dps(hal_config_.mf7025v2.velocity_units_per_dps);

        // Speed-dependent PID gain schedule (RAM writes, volatile)
        mf7->set_speed_pid_adaptation_enabled(hal_config_.mf7025v2.speed_pid_adaptation_enabled);
        mf7->set_speed_pid_adaptation_update_ms(hal_config_.mf7025v2.speed_pid_adaptation_update_ms);
        mf7->set_send_speed_pid(hal_config_.mf7025v2.send_speed_pid);
        mf7->set_send_current_pid(hal_config_.mf7025v2.send_current_pid);
        mf7->set_send_position_pid(hal_config_.mf7025v2.send_position_pid);
        for (const auto& e : hal_config_.mf7025v2.speed_pid_schedule) {
            auto* proto_entry = mf7->add_speed_pid_schedule();
            proto_entry->set_speed_rpm(e.speed_rpm);
            proto_entry->set_current_kp(e.current_kp);
            proto_entry->set_current_ki(e.current_ki);
            proto_entry->set_speed_kp(e.speed_kp);
            proto_entry->set_speed_ki(e.speed_ki);
            proto_entry->set_speed_filter_hz(e.speed_filter_hz);
            proto_entry->set_position_kp(e.position_kp);
            proto_entry->set_position_ki(e.position_ki);
        }
        
        return true;
    }
    
    bool setHALConfig(const ::astro_mount::HALConfigRequest& request) {
        // When there is no HAL interface (simulated mode, default constructor),
        // we can still update the config in memory for gamepad, PID, safety etc.
        if (!hal_interface_) {
            MOUNT_LOG_INFO("setHALConfig: no HAL interface, updating config in memory only");
            const auto& req_config = request.config();
            
            // Update gamepad config in place. The value fields are optional in
            // the proto, so an explicit 0 / empty string is applied while a
            // field that was not supplied keeps its current value.
            if (req_config.has_gamepad()) {
                const auto& gp = req_config.gamepad();
                if (gp.has_device_path())
                    hal_config_.gamepad.device_path = gp.device_path();
                if (gp.has_dead_zone())
                    hal_config_.gamepad.deadzone = gp.dead_zone();
                if (gp.has_sensitivity())
                    hal_config_.gamepad.sensitivity = gp.sensitivity();
                if (gp.has_read_frequency() && gp.read_frequency() > 0.0)
                    hal_config_.gamepad.update_rate_hz = gp.read_frequency();
                hal_config_.gamepad.autostart = gp.autostart();
                hal_config_.gamepad.gamepad_mode = static_cast<int>(gp.gamepad_mode());
                gamepad_mode_ = hal_config_.gamepad.gamepad_mode;
            }
            
            // Update PID config in place
            if (req_config.has_pid_params()) {
                const auto& pid = req_config.pid_params();
                if (pid.kp() != 0.0) hal_config_.pid_params.kp = pid.kp();
                if (pid.ki() != 0.0) hal_config_.pid_params.ki = pid.ki();
                if (pid.kd() != 0.0) hal_config_.pid_params.kd = pid.kd();
                if (pid.integral_limit() != 0.0) hal_config_.pid_params.integral_limit = pid.integral_limit();
                if (pid.output_limit() != 0.0) hal_config_.pid_params.output_limit = pid.output_limit();
                if (pid.anti_windup_gain() != 0.0) hal_config_.pid_params.anti_windup_gain = pid.anti_windup_gain();
                hal_config_.pid_params.enable_anti_windup = pid.enable_anti_windup();
            }
            
            // Update safety config in place
            if (req_config.has_safety()) {
                const auto& saf = req_config.safety();
                hal_config_.safety.enable_limits = saf.enable_limits();
                hal_config_.safety.enable_emergency_stop = saf.enable_emergency_stop();
                if (saf.emergency_stop_timeout_ms() != 0)
                    hal_config_.safety.emergency_stop_timeout_ms = saf.emergency_stop_timeout_ms();
                hal_config_.safety.enable_temperature_monitoring = saf.enable_temperature_monitoring();
                hal_config_.safety.enable_current_monitoring = saf.enable_current_monitoring();
                hal_config_.safety.enable_voltage_monitoring = saf.enable_voltage_monitoring();
                if (saf.min_voltage() != 0.0) hal_config_.safety.min_voltage = saf.min_voltage();
                if (saf.max_voltage() != 0.0) hal_config_.safety.max_voltage = saf.max_voltage();
                if (saf.monitoring_rate() != 0) hal_config_.safety.monitoring_rate = saf.monitoring_rate();
            }
            
            // Update MF7025v2 trace flags in place
            hal_config_.mf7025v2.can_trace = req_config.can_trace();
            hal_config_.mf7025v2.can_trace_read_state = req_config.can_trace_read_state();
            // Update MF7025v2 full config if present
            if (req_config.has_mf7025v2()) {
                const auto& mf7 = req_config.mf7025v2();
                if (!mf7.can_interface().empty())
                    hal_config_.mf7025v2.can_interface = mf7.can_interface();
                if (mf7.bitrate() != 0)
                    hal_config_.mf7025v2.bitrate = mf7.bitrate();
                if (mf7.sdo_timeout_ms() != 0)
                    hal_config_.mf7025v2.sdo_timeout_ms = mf7.sdo_timeout_ms();
                if (mf7.position_units_per_degree() != 0.0)
                    hal_config_.mf7025v2.position_units_per_degree = mf7.position_units_per_degree();
                if (mf7.velocity_units_per_dps() != 0.0)
                    hal_config_.mf7025v2.velocity_units_per_dps = mf7.velocity_units_per_dps();

                // Speed-dependent PID gain schedule (RAM writes, volatile)
                // Booleans are applied unconditionally (proto3 scalar, like can_trace)
                hal_config_.mf7025v2.speed_pid_adaptation_enabled = mf7.speed_pid_adaptation_enabled();
                if (mf7.speed_pid_adaptation_update_ms() != 0.0)
                    hal_config_.mf7025v2.speed_pid_adaptation_update_ms = mf7.speed_pid_adaptation_update_ms();
                hal_config_.mf7025v2.send_speed_pid = mf7.send_speed_pid();
                hal_config_.mf7025v2.send_current_pid = mf7.send_current_pid();
                hal_config_.mf7025v2.send_position_pid = mf7.send_position_pid();
                if (mf7.speed_pid_schedule_size() > 0) {
                    hal_config_.mf7025v2.speed_pid_schedule.clear();
                    for (int i = 0; i < mf7.speed_pid_schedule_size(); ++i) {
                        const auto& pe = mf7.speed_pid_schedule(i);
                        hal::SpeedPidEntry entry;
                        entry.speed_rpm = pe.speed_rpm();
                        entry.current_kp = pe.current_kp();
                        entry.current_ki = pe.current_ki();
                        entry.speed_kp = pe.speed_kp();
                        entry.speed_ki = pe.speed_ki();
                        entry.speed_filter_hz = pe.speed_filter_hz();
                        entry.position_kp = pe.position_kp();
                        entry.position_ki = pe.position_ki();
                        hal_config_.mf7025v2.speed_pid_schedule.push_back(entry);
                    }
                }
            }
            
            // Persist to disk if a config file path has been set
            if (!config_file_path_.empty()) {
                saveConfigToFile();
            }
            
            return true;
        }
        
        const auto& req_config = request.config();
        MOUNT_LOG_INFO("setHALConfig: has_gamepad={} has_simulated={} has_safety={} has_pid={}",
                       req_config.has_gamepad(), req_config.has_simulated(),
                       req_config.has_safety(), req_config.has_pid_params());
        
        // Start from the CURRENT config so that partial updates don't
        // overwrite untouched fields with defaults
        hal::HALConfig new_config = hal_config_;
        
        // Map HAL type (only if explicitly set — proto3 default is HAL_SIMULATED=0)
        if (req_config.type() != ::astro_mount::HAL_SIMULATED || req_config.name() != "") {
            switch (req_config.type()) {
                case ::astro_mount::HAL_SIMULATED:
                    new_config.type = hal::HALType::SIMULATED;
                    break;
                case ::astro_mount::HAL_SERIAL:
                    new_config.type = hal::HALType::SERIAL;
                    break;
                case ::astro_mount::HAL_ETHERNET:
                    new_config.type = hal::HALType::ETHERNET;
                    break;
                case ::astro_mount::HAL_CUSTOM:
                    new_config.type = hal::HALType::CUSTOM;
                    break;
                default:
                    break;
            }
        }
        if (!req_config.name().empty()) {
            new_config.name = req_config.name();
        }
        
        // Simulated config
        if (req_config.has_simulated()) {
            new_config.simulated.enable_simulation = req_config.simulated().enable_simulation();
            new_config.simulated.simulation_update_rate = req_config.simulated().simulation_update_rate();
            new_config.simulated.position_noise_stddev = req_config.simulated().position_noise_stddev();
            new_config.simulated.velocity_noise_stddev = req_config.simulated().velocity_noise_stddev();
            new_config.simulated.simulate_errors = req_config.simulated().simulate_errors();
            new_config.simulated.error_probability = req_config.simulated().error_probability();
        }
        
        // Serial config
        if (req_config.has_serial()) {
            new_config.serial.port = req_config.serial().port();
            new_config.serial.baud_rate = req_config.serial().baud_rate();
            new_config.serial.protocol = req_config.serial().protocol();
            new_config.serial.data_bits = req_config.serial().data_bits();
            new_config.serial.stop_bits = req_config.serial().stop_bits();
            new_config.serial.parity = req_config.serial().parity();
            new_config.serial.timeout_ms = req_config.serial().timeout_ms();
        }
        
        // Ethernet config
        if (req_config.has_ethernet()) {
            new_config.ethernet.ip_address = req_config.ethernet().ip_address();
            new_config.ethernet.port = req_config.ethernet().port();
            new_config.ethernet.protocol = req_config.ethernet().protocol();
            new_config.ethernet.timeout_ms = req_config.ethernet().timeout_ms();
            new_config.ethernet.retry_count = req_config.ethernet().retry_count();
        }
        
        // Gamepad config. Optional proto fields let us apply an explicit
        // 0 / empty value without clobbering fields that were not supplied.
        if (req_config.has_gamepad()) {
            const auto& gp = req_config.gamepad();
            if (gp.has_device_path())
                new_config.gamepad.device_path = gp.device_path();
            if (gp.has_dead_zone())
                new_config.gamepad.deadzone = gp.dead_zone();
            if (gp.has_sensitivity())
                new_config.gamepad.sensitivity = gp.sensitivity();
            if (gp.has_read_frequency() && gp.read_frequency() > 0.0)
                new_config.gamepad.update_rate_hz = gp.read_frequency();
            // autostart is a boolean – proto3 default is false, so we always apply it
            new_config.gamepad.autostart = gp.autostart();
            // gamepad_mode: proto3 default is GAMEPAD_RAW=0, always apply
            new_config.gamepad.gamepad_mode = static_cast<int>(gp.gamepad_mode());
        }
        
        // Axis config: update invert_direction from proto axes
        for (int i = 0; i < req_config.axes_size() && i < static_cast<int>(new_config.axes.size()); ++i) {
            const auto& proto_axis = req_config.axes(i);
            if (proto_axis.id() == new_config.axes[i].id) {
                new_config.axes[i].invert_direction = proto_axis.invert_direction();
            }
        }
        
        // MF7025v2 trace flags (always apply — booleans, proto3 default is false)
        new_config.mf7025v2.can_trace = req_config.can_trace();
        new_config.mf7025v2.can_trace_read_state = req_config.can_trace_read_state();

        // MF7025v2 full config (CAN interface, bitrate, timeouts, scaling)
        if (req_config.has_mf7025v2()) {
            const auto& mf7 = req_config.mf7025v2();
            if (!mf7.can_interface().empty())
                new_config.mf7025v2.can_interface = mf7.can_interface();
            if (mf7.bitrate() != 0)
                new_config.mf7025v2.bitrate = mf7.bitrate();
            if (mf7.sdo_timeout_ms() != 0)
                new_config.mf7025v2.sdo_timeout_ms = mf7.sdo_timeout_ms();
            if (mf7.position_units_per_degree() != 0.0)
                new_config.mf7025v2.position_units_per_degree = mf7.position_units_per_degree();
            if (mf7.velocity_units_per_dps() != 0.0)
                new_config.mf7025v2.velocity_units_per_dps = mf7.velocity_units_per_dps();

            // Speed-dependent PID gain schedule (RAM writes, volatile)
            // Booleans are applied unconditionally (proto3 scalar, like can_trace)
            new_config.mf7025v2.speed_pid_adaptation_enabled = mf7.speed_pid_adaptation_enabled();
            if (mf7.speed_pid_adaptation_update_ms() != 0.0)
                new_config.mf7025v2.speed_pid_adaptation_update_ms = mf7.speed_pid_adaptation_update_ms();
            new_config.mf7025v2.send_speed_pid = mf7.send_speed_pid();
            new_config.mf7025v2.send_current_pid = mf7.send_current_pid();
            new_config.mf7025v2.send_position_pid = mf7.send_position_pid();
            if (mf7.speed_pid_schedule_size() > 0) {
                new_config.mf7025v2.speed_pid_schedule.clear();
                for (int i = 0; i < mf7.speed_pid_schedule_size(); ++i) {
                    const auto& pe = mf7.speed_pid_schedule(i);
                    hal::SpeedPidEntry entry;
                    entry.speed_rpm = pe.speed_rpm();
                    entry.current_kp = pe.current_kp();
                    entry.current_ki = pe.current_ki();
                    entry.speed_kp = pe.speed_kp();
                    entry.speed_ki = pe.speed_ki();
                    entry.speed_filter_hz = pe.speed_filter_hz();
                    entry.position_kp = pe.position_kp();
                    entry.position_ki = pe.position_ki();
                    new_config.mf7025v2.speed_pid_schedule.push_back(entry);
                }
            }
        }
        
        // PID config
        if (req_config.has_pid_params()) {
            const auto& pid = req_config.pid_params();
            if (pid.kp() != 0.0) new_config.pid_params.kp = pid.kp();
            if (pid.ki() != 0.0) new_config.pid_params.ki = pid.ki();
            if (pid.kd() != 0.0) new_config.pid_params.kd = pid.kd();
            if (pid.integral_limit() != 0.0) new_config.pid_params.integral_limit = pid.integral_limit();
            if (pid.output_limit() != 0.0) new_config.pid_params.output_limit = pid.output_limit();
            if (pid.anti_windup_gain() != 0.0) new_config.pid_params.anti_windup_gain = pid.anti_windup_gain();
            new_config.pid_params.enable_anti_windup = pid.enable_anti_windup();
        }
        
        // Safety config
        if (req_config.has_safety()) {
            const auto& saf = req_config.safety();
            new_config.safety.enable_limits = saf.enable_limits();
            new_config.safety.enable_emergency_stop = saf.enable_emergency_stop();
            if (saf.emergency_stop_timeout_ms() != 0)
                new_config.safety.emergency_stop_timeout_ms = saf.emergency_stop_timeout_ms();
            new_config.safety.enable_temperature_monitoring = saf.enable_temperature_monitoring();
            new_config.safety.enable_current_monitoring = saf.enable_current_monitoring();
            new_config.safety.enable_voltage_monitoring = saf.enable_voltage_monitoring();
            if (saf.min_voltage() != 0.0) new_config.safety.min_voltage = saf.min_voltage();
            if (saf.max_voltage() != 0.0) new_config.safety.max_voltage = saf.max_voltage();
            if (saf.monitoring_rate() != 0) new_config.safety.monitoring_rate = saf.monitoring_rate();
        }
        
        // Check if the config actually changed before doing a full reinit
        // For gamepad-only changes, we can just update the config in place
        bool needs_reinit = (new_config.type != hal_config_.type);
        
        if (!needs_reinit) {
            // Just update config in memory — no HAL restart needed
            hal_config_ = new_config;
            MOUNT_LOG_INFO("setHALConfig: config updated in place (no reinit required)");

            // ── Live speed-PID schedule push ────────────────────────────
            // Reinstall the speed-dependent PID schedule on the running drives
            // immediately so a Web-UI change takes effect WITHOUT a restart.
            // The schedule layout depends on the HAL type:
            //   - MF7025v2: current/speed/position loops via combined 0x31 write
            //   - CANopen:   speed-loop Kp/Ki via 2008h:01h/02h
            // The HAL's applySpeedPidSchedule() re-copies the schedule into
            // each motor; the next setPosition()/setVelocity() call then writes
            // the matching gains to the drive RAM.
            auto push_schedule = [&](std::unique_ptr<hal::MotorControl>& motor) {
                if (!motor) return;
                if (hal_config_.type == hal::HALType::CANOPEN) {
                    motor->applySpeedPidSchedule(
                        hal_config_.canopen.speed_pid_schedule,
                        hal_config_.canopen.speed_pid_adaptation_enabled,
                        hal_config_.canopen.speed_pid_adaptation_update_ms,
                        true, false, false);
                } else {
                    motor->applySpeedPidSchedule(
                        hal_config_.mf7025v2.speed_pid_schedule,
                        hal_config_.mf7025v2.speed_pid_adaptation_enabled,
                        hal_config_.mf7025v2.speed_pid_adaptation_update_ms,
                        hal_config_.mf7025v2.send_speed_pid,
                        hal_config_.mf7025v2.send_current_pid,
                        hal_config_.mf7025v2.send_position_pid);
                }
            };
            push_schedule(hal_axis1_motor_);
            push_schedule(hal_axis2_motor_);

            // Persist to disk
            if (!config_file_path_.empty()) {
                saveConfigToFile();
            }
            return true;
        }
        
        // Shutdown current HAL and re-initialize with new config
        // First disable and reset component instances
        if (hal_axis1_motor_) hal_axis1_motor_->disable();
        if (hal_axis2_motor_) hal_axis2_motor_->disable();
        
        hal_sensor_interface_.reset();
        hal_safety_monitor_.reset();
        hal_axis1_encoder_.reset();
        hal_axis2_encoder_.reset();
        hal_axis1_motor_.reset();
        hal_axis2_motor_.reset();
        
        hal_interface_->stop();
        hal_interface_->shutdown();
        
        // Initialize with new config
        if (!hal_interface_->initialize(new_config)) {
            MOUNT_LOG_ERROR("setHALConfig: hal_interface_->initialize() failed");
            // Restore old config on failure
            hal_interface_->initialize(hal_config_);
            return false;
        }
        
        // Re-create component instances
        hal_axis1_motor_ = hal_interface_->createMotorControl(0);
        hal_axis2_motor_ = hal_interface_->createMotorControl(1);
        hal_axis1_encoder_ = hal_interface_->createEncoderReader(0);
        hal_axis2_encoder_ = hal_interface_->createEncoderReader(1);
        hal_safety_monitor_ = hal_interface_->createSafetyMonitor();
        hal_sensor_interface_ = hal_interface_->createSensorInterface();
        
        // Re-enable motors
        if (hal_axis1_motor_) hal_axis1_motor_->enable();
        if (hal_axis2_motor_) hal_axis2_motor_->enable();
        
        if (hal_interface_->start()) {
            hal_config_ = new_config;
            MOUNT_LOG_INFO("setHALConfig: HAL reinit successful");
            // Persist to disk
            if (!config_file_path_.empty()) {
                saveConfigToFile();
            }
            return true;
        }
        
        MOUNT_LOG_ERROR("setHALConfig: hal_interface_->start() failed");
        return false;
    }
    
    bool getHALStatus(::astro_mount::HALStatus& status) const {
        // Populate gamepad state first — it's independent of the HAL
        // interface and must always be reported so the UI can show the
        // connection status even when no CANopen / serial HAL is loaded.
        auto populateGamepad = [&]() {
            auto* gs = status.mutable_gamepad();
            if (gamepad_input_ && gamepad_input_->isConnected()) {
                auto state = gamepad_input_->readState();
                gs->set_connected(state.connected);
                gs->set_device_name(gamepad_input_->getDeviceName());
                gs->set_axis_lx(state.axis_lx);
                gs->set_axis_ly(state.axis_ly);
                gs->set_axis_rx(state.axis_rx);
                gs->set_axis_ry(state.axis_ry);
                gs->set_axis_trigger_l(state.axis_trigger_l);
                gs->set_axis_trigger_r(state.axis_trigger_r);
                gs->set_pov_hat(state.pov_hat);
                gs->set_button_stop(state.button_stop);
                gs->set_button_emergency_stop(state.button_emergency_stop);
                gs->set_button_park(state.button_park);
                gs->set_button_speed_up(state.button_speed_up);
                gs->set_button_speed_down(state.button_speed_down);
                gs->set_button_manual_toggle(state.button_manual_toggle);
                gs->set_button_home(state.button_home);
                // NEW: extended button states
                gs->set_button_bootstrap_calibrate(state.button_bootstrap_calibrate);
                gs->set_button_tpoint_calibrate(state.button_tpoint_calibrate);
                gs->set_button_meridian_flip(state.button_meridian_flip);
                gs->set_button_mode_cycle(state.button_mode_cycle);
                gs->set_button_clear_errors(state.button_clear_errors);
                gs->set_button_unpark(state.button_unpark);
                gs->set_axis_count(gamepad_input_->getAxisCount());
                gs->set_button_count(gamepad_input_->getButtonCount());
                gs->set_gamepad_mode(static_cast<::astro_mount::GamepadMode>(gamepad_mode_));
                gs->set_bootstrap_calibrated(bootstrap_calibrated_);
                gs->set_tpoint_calibrated(tpoint_calibrated_);
                gs->set_max_velocity(gamepad_max_velocity_);
            } else {
                gs->set_connected(false);
                gs->set_gamepad_mode(static_cast<::astro_mount::GamepadMode>(gamepad_mode_));
                gs->set_bootstrap_calibrated(bootstrap_calibrated_);
                gs->set_tpoint_calibrated(tpoint_calibrated_);
                gs->set_max_velocity(gamepad_max_velocity_);
            }
        };

        // Always return basic status even without a live HAL interface,
        // so the UI can show connection state (e.g. gamepad disconnected).
        if (!hal_interface_) {
            status.set_initialized(false);
            status.set_running(false);
            status.set_type(::astro_mount::HAL_SIMULATED);
            status.set_platform_name("HAL not active");
            status.set_hardware_version("N/A");
            status.set_status_message("No HAL interface loaded");
            status.set_error_message("");
            *status.mutable_timestamp() = TimeUtil::GetCurrentTime();
            populateGamepad();
            return true;
        }
        
        status.set_initialized(hal_interface_->isInitialized());
        status.set_running(hal_interface_->isRunning());
        
        // Map HAL type
        switch (hal_config_.type) {
            case hal::HALType::SIMULATED:
                status.set_type(::astro_mount::HAL_SIMULATED);
                break;
            case hal::HALType::SERIAL:
                status.set_type(::astro_mount::HAL_SERIAL);
                break;
            case hal::HALType::ETHERNET:
                status.set_type(::astro_mount::HAL_ETHERNET);
                break;
            case hal::HALType::CUSTOM:
                status.set_type(::astro_mount::HAL_CUSTOM);
                break;
        }
        
        status.set_platform_name(hal_interface_->getPlatformName());
        status.set_hardware_version(hal_interface_->getHardwareVersion());
        status.set_status_message(hal_interface_->getStatus());
        status.set_error_message(hal_interface_->getErrorMessages());
        
        // Map supported features
        auto features = hal_interface_->getSupportedFeatures();
        for (const auto& feature : features) {
            switch (feature) {
                case hal::HALFeature::FIELD_BUS_SUPPORT:
                    status.add_supported_features("FIELD_BUS_SUPPORT");
                    break;
                case hal::HALFeature::SERIAL_SUPPORT:
                    status.add_supported_features("SERIAL_SUPPORT");
                    break;
                case hal::HALFeature::ETHERNET_SUPPORT:
                    status.add_supported_features("ETHERNET_SUPPORT");
                    break;
                case hal::HALFeature::PID_CONTROL:
                    status.add_supported_features("PID_CONTROL");
                    break;
                case hal::HALFeature::TRAJECTORY_CONTROL:
                    status.add_supported_features("TRAJECTORY_CONTROL");
                    break;
                case hal::HALFeature::ENCODER_FEEDBACK:
                    status.add_supported_features("ENCODER_FEEDBACK");
                    break;
                case hal::HALFeature::SAFETY_MONITORING:
                    status.add_supported_features("SAFETY_MONITORING");
                    break;
                case hal::HALFeature::SENSOR_MONITORING:
                    status.add_supported_features("SENSOR_MONITORING");
                    break;
                case hal::HALFeature::REAL_TIME_CONTROL:
                    status.add_supported_features("REAL_TIME_CONTROL");
                    break;
                case hal::HALFeature::MANUAL_CONTROL:
                    status.add_supported_features("MANUAL_CONTROL");
                    break;
            }
        }
        
        populateGamepad();
        
        // Set timestamp
        *status.mutable_timestamp() = google::protobuf::util::TimeUtil::GetCurrentTime();
        
        return true;
    }
    
    bool reinitializeHAL(const ::astro_mount::HALReinitRequest& request) {
        if (!hal_interface_) {
            return false;
        }
        
        // Shut down current HAL
        if (hal_axis1_motor_) hal_axis1_motor_->disable();
        if (hal_axis2_motor_) hal_axis2_motor_->disable();
        
        hal_sensor_interface_.reset();
        hal_safety_monitor_.reset();
        hal_axis1_encoder_.reset();
        hal_axis2_encoder_.reset();
        hal_axis1_motor_.reset();
        hal_axis2_motor_.reset();
        
        hal_interface_->stop();
        hal_interface_->shutdown();
        
        // Re-initialize with stored config
        if (!hal_interface_->initialize(hal_config_)) {
            return false;
        }
        
        // Re-create component instances
        hal_axis1_motor_ = hal_interface_->createMotorControl(0);
        hal_axis2_motor_ = hal_interface_->createMotorControl(1);
        hal_axis1_encoder_ = hal_interface_->createEncoderReader(0);
        hal_axis2_encoder_ = hal_interface_->createEncoderReader(1);
        hal_safety_monitor_ = hal_interface_->createSafetyMonitor();
        hal_sensor_interface_ = hal_interface_->createSensorInterface();
        
        // Re-enable motors
        if (hal_axis1_motor_) hal_axis1_motor_->enable();
        if (hal_axis2_motor_) hal_axis2_motor_->enable();
        
        if (request.force_restart()) {
            if (!hal_interface_->start()) {
                return false;
            }
        } else if (!hal_interface_->isRunning()) {
            if (!hal_interface_->start()) {
                return false;
            }
        }
        
        return true;
    }

    bool restart() {
        // Soft restart: shutdown + reinitialize, preserving calibration data.
        MOUNT_LOG_INFO("Soft restart requested");
        if (!config_file_path_.empty()) {
            // Reload config from file, then reinitialize
            shutdown();
            // Re-initialize with current config (calibration data preserved via member variables)
            return initialize(config_);
        }
        return false;
    }

    bool hardRestart() {
        // Hard restart: shutdown + reinitialize, discarding calibration data.
        MOUNT_LOG_INFO("Hard restart requested");
        // Clear all calibration state
        tpoint_measurements_.clear();
        bootstrap_measurements_.clear();
        tpoint_calibrated_ = false;
        bootstrap_calibrated_ = false;
        if (tpoint_model_) {
            tpoint_model_->clearMeasurements();
        }
        shutdown();
        return initialize(config_);
    }
    
    /**
     * @brief Get field rotation parameters (computed rates)
     * @return Field rotation parameters
     */
    ::astro_mount::FieldRotationParams getFieldRotationParams() const {
        ::astro_mount::FieldRotationParams params;
        
        // Compute field rotation rate using the standard formula:
        // rotation_rate = -sidereal_rate * cos(latitude) / sin(altitude)
        double latitude_rad = config_.mount_config.latitude * M_PI / 180.0;
        double altitude_rad = 45.0 * M_PI / 180.0; // default
        double azimuth_rad = 0.0;
        
        // Estimate altitude/azimuth from current tracking state if available
        if (state_ == MountStatus::State::TRACKING || state_ == MountStatus::State::SLEWING) {
            try {
                if (astro_calc_) {
                    double jd = core::AstronomicalCalculations::getCurrentJulianDate();
                    auto alt_az = astro_calc_->equatorialToHorizontal(
                        tracking_target_ra_hours_, tracking_target_dec_deg_, jd);
                    altitude_rad = std::get<0>(alt_az) * M_PI / 180.0;
                    azimuth_rad = std::get<1>(alt_az) * M_PI / 180.0;
                }
            } catch (...) {
                altitude_rad = 45.0 * M_PI / 180.0;
            }
        }
        
        // Sidereal rate: Earth rotates 360° in 86164 seconds (sidereal day)
        // = 360.0 / 86164.0 degrees/s ≈ 0.004178 deg/s
        const double sidereal_rate_deg_s = 360.0 / 86164.0;
        const double sidereal_rate_rad = sidereal_rate_deg_s * M_PI / 180.0;
        
        // Avoid division by zero at zenith
        double sin_alt = std::sin(altitude_rad);
        if (std::abs(sin_alt) < 0.01) {
            sin_alt = (sin_alt >= 0) ? 0.01 : -0.01;
        }
        
        double rotation_rate_rad = -sidereal_rate_rad * std::cos(latitude_rad) / sin_alt;
        double rotation_rate_deg_s = rotation_rate_rad * 180.0 / M_PI;
        
        params.computed_rate_deg_s = rotation_rate_deg_s;
        params.latitude_deg = config_.mount_config.latitude;
        params.altitude_deg = altitude_rad * 180.0 / M_PI;
        params.azimuth_deg = azimuth_rad * 180.0 / M_PI;
        {
            // Guard against a data race with setEnvironmentalParams() (gRPC thread).
            std::shared_lock<std::shared_mutex> env_lock(*env_mutex_);
            params.temperature_c = env_temperature_;
        }
        params.flexure_correction_deg = 0.0;
        params.applied_correction_deg = 0.0;
        
        return params;
    }

    // Publicly accessible callback storage
    std::function<void(const MountStatus&)> status_callback_;
    std::function<void(const std::string&)> error_callback_;
    std::string error_message_;
    std::string config_file_path_;
    // Dedicated sidecar for persisting the Home reference frame
    // (home_offset_axis1/2 + homed).  Kept separate from the main config file
    // so saving runtime state never overwrites the user configuration.
    std::string home_state_path_;

    // LX200 serial interface
    std::unique_ptr<LX200Server> lx200_server_;

    /**
     * @brief Build a MountStatus snapshot and invoke status_callback_ if set.
     *
     * Must be called WITHOUT holding state_mutex_ to prevent deadlock when the
     * user's callback re-enters the controller (e.g. calls getStatus()).
     * The status snapshot is built under the lock, then the callback is invoked
     * after releasing the lock.
     */
    void notifyStatusChanged() {
        // Re-entrancy guard: if the status_callback_ triggers another state
        // change that calls notifyStatusChanged() again, skip the recursive
        // call. The outer call's snapshot is already being delivered.
        if (notify_in_progress_.exchange(true)) {
            return;
        }
        
        MountStatus status;
        {
            std::shared_lock<std::shared_mutex> lock(*state_mutex_);
            status.state = state_;
            // Report the physical servo position (single source of truth),
            // matching getStatus() — not the internal tracking-loop state.
            status.axis1_position = raw_servo_axis1_position_;
            status.axis2_position = raw_servo_axis2_position_;
            {
                std::shared_lock<std::shared_mutex> rate_lock(*rate_mutex_);
                status.axis1_rate = axis1_rate_;
                status.axis2_rate = axis2_rate_;
            }
            status.axis1_target = axis1_target_;
            status.axis2_target = axis2_target_;
            status.encoders_active = encoders_active_;
            status.guider_active = guider_active_;
            status.tpoint_calibrated = tpoint_calibrated_;
            status.tracking_error_ra = tracking_error_ra_;
            status.tracking_error_dec = tracking_error_dec_;
            status.timestamp = std::chrono::system_clock::now();
            status.error_message = error_message_;
            status.meridian_flip_pending = meridian_flip_pending_;
            status.meridian_flip_in_progress = meridian_flip_in_progress_;
            status.pier_side = pier_side_;
            status.time_to_meridian = time_to_meridian_;
            status.soft_limit_warning_active = soft_limit_warning_active_;
            status.soft_limit_deceleration_active = soft_limit_deceleration_active_;
            status.soft_limit_distance_axis1 = soft_limit_distance_axis1_;
            status.soft_limit_distance_axis2 = soft_limit_distance_axis2_;
            status.soft_limit_warning_message = soft_limit_warning_message_;
            
            // Compute telescope axis positions (servo ÷ gear_ratio, normalized).
            // Mirrors the logic in getStatus() so callback subscribers receive
            // the same telescope positions as gRPC polling clients.
            // Uses raw_servo_axis1_position_ (CANopen ground-truth) for
            // consistency with getStatus().
            double ha_gear = config_.mount_config.ha_axis_params.gear_ratio;
            double dec_gear = config_.mount_config.dec_axis_params.gear_ratio;
            if (ha_gear < 1.0) ha_gear = 360.0;
            if (dec_gear < 1.0) dec_gear = 360.0;
            
            double raw_tel_axis1 = raw_servo_axis1_position_ / ha_gear;
            double raw_tel_axis2 = raw_servo_axis2_position_ / dec_gear;
            
            // Normalize telescope positions to [0°, 360°) for consistent display.
            if (config_.mount_config.mount_type == config::MountType::EQUATORIAL) {
                raw_tel_axis1 = std::fmod(raw_tel_axis1, 360.0);
                if (raw_tel_axis1 < 0.0) raw_tel_axis1 += 360.0;
                if (raw_tel_axis2 > 90.0) raw_tel_axis2 = 180.0 - raw_tel_axis2;
                if (raw_tel_axis2 < -90.0) raw_tel_axis2 = -180.0 - raw_tel_axis2;
                raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
                if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
            } else if (config_.mount_config.mount_type == config::MountType::ALT_AZ) {
                if (raw_tel_axis1 > 90.0) raw_tel_axis1 = 90.0;
                if (raw_tel_axis1 < 0.0) raw_tel_axis1 = 0.0;
                raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
                if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
            } else {  // CASUAL
                if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                    // axis1 = hour-angle-like (θ2) → [0°, 360°); axis2 = dec-like (θ1)
                    // → fold to [-90°, 90°] then wrap (mirrors getStatus()).
                    raw_tel_axis1 = std::fmod(raw_tel_axis1, 360.0);
                    if (raw_tel_axis1 < 0.0) raw_tel_axis1 += 360.0;
                    if (raw_tel_axis2 > 90.0) raw_tel_axis2 = 180.0 - raw_tel_axis2;
                    if (raw_tel_axis2 < -90.0) raw_tel_axis2 = -180.0 - raw_tel_axis2;
                    raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
                    if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
                } else {
                    // axis1 = altitude-like (θ1) → [-90°, 90°]; axis2 = azimuth-like (θ2)
                    // → [0°, 360°).
                    if (raw_tel_axis1 > 90.0) raw_tel_axis1 = 90.0;
                    if (raw_tel_axis1 < -90.0) raw_tel_axis1 = -90.0;
                    raw_tel_axis2 = std::fmod(raw_tel_axis2, 360.0);
                    if (raw_tel_axis2 < 0.0) raw_tel_axis2 += 360.0;
                }
            }
            
            status.telescope_axis1_position = raw_tel_axis1;
            status.telescope_axis2_position = raw_tel_axis2;
            
            // Bootstrap / encoder status fields (mirrors getStatus())
            status.encoders_absolute = config_.mount_config.encoders_absolute;
            status.bootstrap_mode = static_cast<int>(bootstrap_mode_);
            status.bootstrap_calibrated = bootstrap_calibrated_;
            status.bootstrap_measurement_count = static_cast<int>(bootstrap_measurements_.size());
            status.auto_bootstrap_active = isAutoBootstrapActive();

            // Environmental conditions (mirrors getStatus())
            {
                std::shared_lock<std::shared_mutex> env_lock(*env_mutex_);
                status.env_temperature = env_temperature_;
                status.env_pressure = env_pressure_;
                status.env_humidity = env_humidity_;
            }
        }
        recordStateHistory(status.state, status.error_message);
        if (status_callback_) {
            status_callback_(status);
        }
        notify_in_progress_.store(false);
    }
    
    /**
     * @brief Invoke error_callback_ if set.
     *
     * @note Thread safety: This function performs a read + call on error_callback_
     * without holding a mutex. It relies on the callback being set once during
     * initialization (before any thread starts) and never modified afterward.
     * This is safe because:
     *   1. std::function assignment is NOT atomic (contrary to a common myth),
     *      but the callback is invariant after the first RPC arrives.
     *   2. All setErrorCallback() calls happen during Impl construction or
     *      before threads begin processing requests.
     *   3. If runtime callback changes are needed in the future, a std::mutex
     *      must be added to protect both the read and write of error_callback_.
     */
    void notifyError(const std::string& msg) {
        if (error_callback_) {
            error_callback_(msg);
        }
    }

    // ============================================
    // State-transition / error history
    // ============================================
    //
    // Every state change is recorded together with the reason that caused it:
    // the error message for error transitions, an operator command hint
    // (noteCommandReason()), or a generic description.  The last
    // kTransitionHistoryMax transitions and the last kErrorHistoryMax (3)
    // errors are kept and exposed through gRPC/Web so an operator can see WHY
    // the mount entered its current state.  Previously the cause only existed
    // in the volatile journal/ramlog and was lost on rotation/reboot.

    static constexpr size_t kTransitionHistoryMax = 16;
    static constexpr size_t kErrorHistoryMax = 3;

    /// Record a command hint ("Stop command", "Park command", ...) used as the
    /// reason of the next state transition.  Ignored when stale (> 5 s).
    void noteCommandReason(const std::string& reason) {
        std::lock_guard<std::mutex> lock(history_mutex_);
        pending_reason_hint_ = reason;
        pending_reason_hint_time_ = std::chrono::steady_clock::now();
    }

    static const char* defaultStateReason(MountStatus::State st) {
        switch (st) {
            case MountStatus::State::IDLE:           return "Mount is idle";
            case MountStatus::State::SLEWING:        return "Slew in progress";
            case MountStatus::State::TRACKING:       return "Tracking started";
            case MountStatus::State::MERIDIAN_FLIP:  return "Meridian flip in progress";
            case MountStatus::State::PARKING:        return "Parking in progress";
            case MountStatus::State::PARKED:         return "Park position reached";
            case MountStatus::State::ERROR:          return "Controller entered ERROR state";
            case MountStatus::State::INITIALIZING:   return "Initializing";
            case MountStatus::State::UNINITIALIZED:
            default:                                 return "State changed";
        }
    }

    /// Observe the current state/error message and record a transition when the
    /// state changed (or a new error appeared while in ERROR).
    /// Thread-safe: callable from getStatus() (shared lock held) and from
    /// notifyStatusChanged().
    void recordStateHistory(MountStatus::State st, const std::string& error_msg) const {
        std::lock_guard<std::mutex> lock(history_mutex_);
        const auto now = std::chrono::system_clock::now();
        if (!history_initialized_) {
            history_initialized_ = true;
            history_last_state_ = st;
            history_last_error_ = error_msg;
            // Record the initial state as a transition too, so the Web UI has
            // a reason to show right after startup (before the first change).
            MountController::StateTransition tr;
            tr.timestamp = now;
            tr.from = MountStatus::State::UNINITIALIZED;
            tr.to = st;
            tr.reason = !error_msg.empty() ? error_msg : "Controller initialized";
            transition_history_.push_back(tr);
            if (st == MountStatus::State::ERROR) {
                MountController::StateError err;
                err.timestamp = now;
                err.from = MountStatus::State::UNINITIALIZED;
                err.message = tr.reason;
                error_history_.push_back(err);
            }
            return;
        }
        if (st != history_last_state_) {
            std::string reason = error_msg;
            if (!reason.empty()) {
                pending_reason_hint_.clear();
            } else {
                const bool hint_fresh =
                    !pending_reason_hint_.empty() &&
                    std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - pending_reason_hint_time_).count() < 5.0;
                if (hint_fresh) reason = pending_reason_hint_;
                pending_reason_hint_.clear();
                if (reason.empty()) reason = defaultStateReason(st);
            }
            MountController::StateTransition tr;
            tr.timestamp = now;
            tr.from = history_last_state_;
            tr.to = st;
            tr.reason = reason;
            transition_history_.push_back(tr);
            while (transition_history_.size() > kTransitionHistoryMax) {
                transition_history_.pop_front();
            }
            if (st == MountStatus::State::ERROR) {
                MountController::StateError err;
                err.timestamp = now;
                err.from = history_last_state_;
                err.message = reason;
                error_history_.push_back(err);
                while (error_history_.size() > kErrorHistoryMax) {
                    error_history_.pop_front();
                }
            }
            history_last_state_ = st;
            history_last_error_ = error_msg;
            return;
        }
        // Same state: a changed error message while in ERROR is still a new error.
        if (st == MountStatus::State::ERROR && !error_msg.empty() &&
            error_msg != history_last_error_) {
            MountController::StateError err;
            err.timestamp = now;
            err.from = st;
            err.message = error_msg;
            error_history_.push_back(err);
            while (error_history_.size() > kErrorHistoryMax) {
                error_history_.pop_front();
            }
        }
        history_last_error_ = error_msg;
    }

    std::string getStateReason() const {
        std::lock_guard<std::mutex> lock(history_mutex_);
        if (transition_history_.empty()) return {};
        return transition_history_.back().reason;
    }

    std::vector<MountController::StateTransition> getRecentStateTransitions(size_t max_count) const {
        std::lock_guard<std::mutex> lock(history_mutex_);
        const size_t n = (max_count < transition_history_.size())
                             ? max_count : transition_history_.size();
        return std::vector<MountController::StateTransition>(
            transition_history_.end() - static_cast<std::ptrdiff_t>(n),
            transition_history_.end());
    }

    std::vector<MountController::StateError> getRecentErrors(size_t max_count) const {
        std::lock_guard<std::mutex> lock(history_mutex_);
        const size_t n = (max_count < error_history_.size())
                             ? max_count : error_history_.size();
        return std::vector<MountController::StateError>(
            error_history_.end() - static_cast<std::ptrdiff_t>(n),
            error_history_.end());
    }
    
    // ============================================
    // Meridian Flip API
    // ============================================
    
    /**
     * @brief Manually trigger an immediate meridian flip during tracking
     *
     * Forces the mount to flip to the other pier side by slewing
     * HA+180°, Dec→180°-Dec and resuming tracking.
     *
     * @return True if flip was initiated
     */
    bool executeMeridianFlip() {
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            
            if (state_ != MountStatus::State::TRACKING) {
                MOUNT_LOG_WARN("executeMeridianFlip rejected: state is not TRACKING");
                return false;
            }
            if (!config_.safety_config.meridian_flip_enabled) {
                MOUNT_LOG_WARN("executeMeridianFlip rejected: meridian flip is disabled");
                return false;
            }
            if (config_.mount_config.mount_type != config::MountType::EQUATORIAL) {
                MOUNT_LOG_WARN("executeMeridianFlip rejected: mount type is not EQUATORIAL"
                              " (CASUAL and ALT_AZ mounts do not support meridian flips)");
                return false;
            }
            if (meridian_flip_in_progress_) {
                MOUNT_LOG_WARN("executeMeridianFlip rejected: flip already in progress");
                return false;
            }
            
            // Initiate the flip immediately (no delay)
            state_ = MountStatus::State::MERIDIAN_FLIP;
            meridian_flip_in_progress_ = true;
            flip_start_time_ = std::chrono::steady_clock::now();
            
            computeFlipTargets();
            if (!flip_targets_valid_) {
                // Never drive the mount to an unreachable flip target (2026-11-21:
                // a flip commanded HA=3 633 565° / Dec=132.7° and timed out).
                state_ = MountStatus::State::TRACKING;
                meridian_flip_in_progress_ = false;
                MOUNT_LOG_WARN("Manual meridian flip rejected: computed target is unreachable "
                               "(HA={:.2f}°, Dec={:.2f}° telescope)",
                               flip_ha_target_ / haGear(),
                               foldDecLike(flip_dec_target_ / decGear()));
                return false;
            }

            double jd_flip = core::AstronomicalCalculations::getCurrentJulianDate();
            double lst_flip = core::AstronomicalCalculations::calculateLST(jd_flip, config_.mount_config.longitude);
            const double ha_gear_emf = haGear();
            double ha_hours_flip = axis1_position_ / 15.0 / ha_gear_emf;
            flip_original_ra_ = lst_flip - ha_hours_flip;
            while (flip_original_ra_ < 0.0) flip_original_ra_ += 24.0;
            while (flip_original_ra_ >= 24.0) flip_original_ra_ -= 24.0;
            flip_original_dec_ = axis2_position_;
            
            meridian_flip_pending_ = false;
            
            MOUNT_LOG_INFO("Manual meridian flip triggered: HA target={:.2f}°, Dec target={:.2f}°",
                     flip_ha_target_, flip_dec_target_);
        }  // state_mutex_ released
        
        // Notify status callback outside state_mutex_ lock
        notifyStatusChanged();  // TRACKING → MERIDIAN_FLIP
        
        return true;
    }
    
    /**
     * @brief Check if a meridian flip is pending (waiting for delay to expire)
     * @return True if a flip is pending
     */
    bool isMeridianFlipPending() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return meridian_flip_pending_;
    }
    
    /**
     * @brief Get time to meridian crossing
     * @return Time until meridian crossing in hours (negative if past meridian)
     */
    double getTimeToMeridian() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return time_to_meridian_;
    }
    
    /**
     * @brief Get current pier side
     * @return 1 = East pier (normal), -1 = West pier (flipped)
     */
    int getPierSide() const {
        std::shared_lock<std::shared_mutex> lock(*state_mutex_);
        return pier_side_;
    }
    
    /// Evaluate soft limit zones and return a rate scaling factor.
    /// Computes distance to nearest limit for each axis, sets warning/deceleration flags,
    /// and returns a rate multiplier (1.0 = normal, down to soft_limit_tracking_rate_factor at hard limit).
    /// Must be called with state_mutex_ held.
    double evaluateSoftLimits(double axis1_pos, double axis2_pos) {
        // Guard against NaN/Inf inputs. Non-finite positions would produce NaN distances
        // (NaN - limit = NaN), NaN rate_factor (std::min(NaN, ...) = NaN), and silent
        // propagation through the tracking loop. Return 1.0 (no deceleration) and let
        // the caller's rate_factor NaN guard catch it with a more informative error message.
        if (!std::isfinite(axis1_pos) || !std::isfinite(axis2_pos)) {
            soft_limit_warning_active_ = false;
            soft_limit_deceleration_active_ = false;
            soft_limit_distance_axis1_ = 0.0;
            soft_limit_distance_axis2_ = 0.0;
            soft_limit_warning_message_.clear();
            return 1.0;
        }
        
        if (!config_.safety_config.soft_limits_enabled) {
            soft_limit_warning_active_ = false;
            soft_limit_deceleration_active_ = false;
            soft_limit_distance_axis1_ = 0.0;
            soft_limit_distance_axis2_ = 0.0;
            soft_limit_warning_message_.clear();
            return 1.0;
        }
        
        // Convert servo positions to telescope/mount degrees and delegate the
        // pure zone/rate computation to the unit-testable helper.
        const SoftLimitPolicy policy =
            softLimitPolicyFor(config_.mount_config.mount_type,
                               config_.mount_config.axis_convention);
        const SoftLimitEvaluation eval = computeSoftLimits(
            axis1_pos / haGear(), axis2_pos / decGear(), policy,
            config_.safety_config);

        soft_limit_distance_axis1_ = eval.distance_axis1;
        soft_limit_distance_axis2_ = eval.distance_axis2;
        soft_limit_warning_active_ = eval.warning;
        soft_limit_deceleration_active_ = eval.deceleration;
        soft_limit_warning_message_ = eval.message;
        return eval.rate_factor;
    }
    
private:
    // Effective gear ratio for the HA axis, falling back to 360 when the
    // configuration leaves it unset or zero.  Centralizes the repeated
    // `gear_ratio > 0.0 ? gear_ratio : 360.0` fallback used across the file.
    double haGear() const {
        const double g = config_.mount_config.ha_axis_params.gear_ratio;
        return g > 0.0 ? g : 360.0;
    }

    // Effective gear ratio for the Dec axis (same fallback rule as haGear()).
    double decGear() const {
        const double g = config_.mount_config.dec_axis_params.gear_ratio;
        return g > 0.0 ? g : 360.0;
    }

    // Unified soft-limit check for the target-validation paths
    // {slewToEquatorial, slewToHorizontal, startTracking}.  Inputs are TELESCOPE
    // degrees.  axis1 must be the UNWRAPPED, home-referenced target (the actual
    // shortest-path servo target converted with (target + home_offset)/gear):
    // a ±270° HA range spans 540°, so folding or re-wrapping it by whole turns
    // would either hide a violation or silently command a multi-revolution move.
    // axis2 is folded (Dec-like) and limited only when it is not the periodic
    // azimuth-like axis.
    bool targetExceedsSoftLimits(double telescope_axis1, double telescope_axis2) const {
        const SoftLimitPolicy policy = softLimitPolicyFor(config_.mount_config.mount_type,
                                                          config_.mount_config.axis_convention);
        if (policy.fold_axis2) telescope_axis2 = foldDecLike(telescope_axis2);
        const config::SafetyConfig& s = config_.safety_config;
        bool violation = (telescope_axis1 < s.soft_limit_axis1_min ||
                          telescope_axis1 > s.soft_limit_axis1_max);
        if (policy.limit_axis2) {
            violation = violation || (telescope_axis2 < s.soft_limit_axis2_min ||
                                      telescope_axis2 > s.soft_limit_axis2_max);
        }
        return violation;
    }

    // Unified rate determination — every mount type computes its tracking rates
    // through core::MountKinematics::trackingRates() (see
    // docs/pl/wyznaczanie_predkosci_sledzenia.md §4–§5).  Inputs are TELESCOPE
    // degrees; the result is SERVO degrees/second.
    core::TrackingRates trackingRatesFor(config::TrackingMode mode,
                                         double axis1_tel, double axis2_tel,
                                         double custom_rate_ra_arcsec_s,
                                         double custom_rate_dec_arcsec_s) const {
        return core::MountKinematics(
            config_.mount_config.mount_type,
            config_.mount_config.latitude,
            config_.mount_config.ha_axis_params.gear_ratio,
            config_.mount_config.dec_axis_params.gear_ratio,
            mount_orientation_.quaternion,
            config_.mount_config.axis_convention)
            .trackingRates(mode, axis1_tel, axis2_tel,
                           custom_rate_ra_arcsec_s, custom_rate_dec_arcsec_s,
                           config_.mount_config.max_tracking_rate);
    }

    // ── Deferred-command supervisor ─────────────────────────────────────
    // All auto-restart work runs on this controller-owned thread instead of a
    // detached `std::thread`.  It is started by initialize() and joined by
    // shutdown()/~Impl(), so no deferred action can outlive the Impl or touch
    // a destroyed `this`.
    //
    // External commands (stop/slew/park/startTracking/sync/home) increment
    // `supervisor_generation_` and clear the pending request.  cancelAutoRestart(
    // true) additionally waits until an in-flight supervisor action finishes,
    // so the operator command always wins over a queued restart.
    void startSupervisor() {
        std::lock_guard<std::mutex> lock(supervisor_mutex_);
        if (supervisor_thread_.joinable()) {
            return;
        }
        supervisor_stop_ = false;
        supervisor_busy_ = false;
        has_pending_restart_ = false;
        ++supervisor_generation_;
        supervisor_thread_ = std::thread([this]() { supervisorLoop(); });
    }

    void stopSupervisor() {
        {
            std::lock_guard<std::mutex> lock(supervisor_mutex_);
            supervisor_stop_ = true;
            ++supervisor_generation_;
            has_pending_restart_ = false;
        }
        supervisor_cv_.notify_all();
        if (supervisor_thread_.joinable() &&
            supervisor_thread_.get_id() != std::this_thread::get_id()) {
            supervisor_thread_.join();
        }
    }

    void scheduleAutoRestart(double ra, double dec, config::TrackingMode mode,
                             double rate_ra, double rate_dec) {
        {
            std::lock_guard<std::mutex> lock(supervisor_mutex_);
            if (supervisor_stop_ || !supervisor_thread_.joinable()) {
                MOUNT_LOG_WARN("Auto-restart skipped: supervisor is not running");
                return;
            }
            pending_restart_.ra = ra;
            pending_restart_.dec = dec;
            pending_restart_.mode = mode;
            pending_restart_.rate_ra = rate_ra;
            pending_restart_.rate_dec = rate_dec;
            pending_restart_.generation = ++supervisor_generation_;
            has_pending_restart_ = true;
        }
        supervisor_cv_.notify_all();
    }

    void cancelAutoRestart(bool wait_for_in_flight) {
        {
            std::lock_guard<std::mutex> lock(supervisor_mutex_);
            ++supervisor_generation_;
            has_pending_restart_ = false;
        }
        supervisor_cv_.notify_all();

        if (!wait_for_in_flight) return;
        if (!supervisor_thread_.joinable()) return;
        // Never wait on ourselves: startTracking() is called from the
        // supervisor thread and also invokes this cancellation path.
        if (supervisor_thread_.get_id() == std::this_thread::get_id()) return;

        std::unique_lock<std::mutex> lock(supervisor_mutex_);
        supervisor_idle_cv_.wait(lock, [this]() { return !supervisor_busy_; });
    }

    void supervisorLoop() {
        std::unique_lock<std::mutex> lock(supervisor_mutex_);
        while (!supervisor_stop_) {
            supervisor_cv_.wait(lock, [this]() {
                return supervisor_stop_ || has_pending_restart_;
            });
            if (supervisor_stop_) break;

            DeferredRestart request = pending_restart_;
            has_pending_restart_ = false;
            supervisor_busy_ = true;
            lock.unlock();

            bool run = false;
            {
                // Delay without a blind sleep so a Stop/new command wakes the
                // supervisor immediately and invalidates the request.
                std::unique_lock<std::mutex> wait_lock(supervisor_mutex_);
                const bool cancelled = supervisor_cv_.wait_for(
                    wait_lock, std::chrono::milliseconds(250),
                    [this, &request]() {
                        return supervisor_stop_ ||
                               supervisor_generation_ != request.generation;
                    });
                run = !cancelled;
            }

            if (run) {
                MOUNT_LOG_INFO("Supervisor: executing deferred tracking restart "
                               "(RA={:.4f}h Dec={:.4f}°)",
                               request.ra, request.dec);
                // The recoverable error left the controller in ERROR; clear it
                // (and any drive fault) before starting the new session — the
                // same recovery the operator's Clear Errors action performs.
                clearErrors();
                // This runs on the supervisor thread, never on the tracking
                // work thread that posted the request, so the join performed
                // inside startTracking() cannot self-join.
                startTracking(request.ra, request.dec, request.mode,
                              request.rate_ra, request.rate_dec);
            } else {
                MOUNT_LOG_DEBUG("Supervisor: deferred tracking restart cancelled");
            }

            {
                std::lock_guard<std::mutex> done_lock(supervisor_mutex_);
                supervisor_busy_ = false;
            }
            supervisor_idle_cv_.notify_all();
            lock.lock();
        }
        supervisor_busy_ = false;
        supervisor_idle_cv_.notify_all();
    }

    // Apply the DUT1 (UT1 - UTC) correction used by every sidereal-time
    // calculation (HA slew/tracking, alt/az transforms, meridian flip, INDI
    // LST).  DUT1 is process-wide because there is exactly one Earth rotation
    // reference; IERS keeps |DUT1| <= 0.9 s.
    void applyTimeScalesConfig() {
        const double dut1 = config_.mount_config.dut1_seconds;
        if (!core::AstronomicalCalculations::dut1IsValid(dut1)) {
            MOUNT_LOG_WARN("mount.dut1_seconds={:.3f} s is outside the IERS "
                           "|DUT1| <= 0.9 s range; sidereal time can be off by "
                           "more than 13.5 arcsec.", dut1);
        }
        const double applied = std::isfinite(dut1) ? dut1 : 0.0;
        core::AstronomicalCalculations::setDut1Seconds(applied);
        MOUNT_LOG_INFO("Time scales: DUT1={:.3f} s (UTC->UT1), TT from the SOFA "
                       "leap-second table", applied);
    }

    // Startup validation for tracking-critical configuration.  Emits warnings
    // for values that would silently degrade tracking quality (e.g. a
    // max_tracking_rate below the sidereal servo rate clamps tracking speed and
    // makes objects escape).
    void validateTrackingConfig() {
        const double ha_gear = config_.mount_config.ha_axis_params.gear_ratio;
        const double dec_gear = config_.mount_config.dec_axis_params.gear_ratio;
        if (ha_gear <= 0.0 || dec_gear <= 0.0) {
            MOUNT_LOG_WARN("Mount gear_ratio is non-positive (ha={}, dec={}); "
                           "the controller will fall back to 360.0. Check the "
                           "mount configuration.",
                           ha_gear, dec_gear);
        }
        // The adaptive lead can only move between the configured lead and its
        // maximum.  When both are equal the self-tuning is a no-op, which used to
        // happen silently because tracking_pos_max_lead_seconds was never loaded
        // from the JSON (it stayed at its 2.0 s default).  Warn so a misconfigured
        // pair cannot masquerade as "adaptive lead doesn't work".
        if (config_.mount_config.tracking_pos_max_lead_seconds <
            config_.mount_config.tracking_pos_lead_seconds) {
            MOUNT_LOG_WARN("tracking_pos_max_lead_seconds ({} s) < "
                           "tracking_pos_lead_seconds ({} s): the adaptive lead "
                           "is clamped to the configured lead; raise the maximum "
                           "to enable self-tuning.",
                           config_.mount_config.tracking_pos_max_lead_seconds,
                           config_.mount_config.tracking_pos_lead_seconds);
        } else if (config_.mount_config.tracking_pos_max_lead_seconds ==
                   config_.mount_config.tracking_pos_lead_seconds) {
            MOUNT_LOG_INFO("tracking_pos_max_lead_seconds == "
                           "tracking_pos_lead_seconds ({} s): adaptive lead is "
                           "disabled; the lead stays fixed.",
                           config_.mount_config.tracking_pos_lead_seconds);
        }
        const double eff_gear = ha_gear > 0.0 ? ha_gear : 360.0;
        const double sidereal_servo = 0.004178074 * eff_gear;
        if (config_.mount_config.max_tracking_rate > 0.0 &&
            config_.mount_config.max_tracking_rate < sidereal_servo - 1e-9) {
            MOUNT_LOG_WARN("max_tracking_rate={:.4f}°/s is below the sidereal "
                           "servo rate {:.4f}°/s (gear_ratio={:.1f}). Tracking "
                           "will be clamped below sidereal and objects will drift.",
                           config_.mount_config.max_tracking_rate,
                           sidereal_servo, ha_gear);
        }
    }

    // True when the tracking loop should command Profile Position targets.
    // "position" forces it for every mount type; "velocity" forces Profile
    // Velocity; "auto" (default) selects Profile Position for EVERY mount type.
    // Position mode is closed-loop and independent of the drive's (sometimes
    // inaccurate) velocity feedback (0x606C); velocity mode remains an explicit
    // opt-in via tracking_mode="velocity" or, for EQUATORIAL only,
    // equatorial_tracking_velocity_mode=true.
    bool usePositionTrackingMode() const {
        const std::string& m = config_.mount_config.tracking_mode;
        if (m == "position") return true;
        if (m == "velocity") return false;
        if (config_.mount_config.mount_type == config::MountType::EQUATORIAL &&
            config_.mount_config.equatorial_tracking_velocity_mode) {
            return false;
        }
        return true;
    }

    // Effective tracking-rate cap for position-mode profile velocity / target
    // advancement.  max_tracking_rate is documented in SERVO deg/s, but the Web
    // UI used to write it in telescope deg/s; a sub-sidereal value would clamp
    // the profile velocity to near zero and make the object escape (and the
    // periodic catch-up would then cause step jumps on the axis).  Never let
    // the cap fall below the sidereal servo rate so sidereal tracking always
    // moves at least at the sidereal rate even with a misconfigured value.
    double trackingRateCap(double fallback_servo_rate) const {
        const double cfg = config_.mount_config.max_tracking_rate;
        if (cfg <= 0.0) return fallback_servo_rate;
        return std::max(cfg, fallback_servo_rate);
    }

    // Position-dependent mount-frame tracking rates for ALT_AZ / CASUAL.
    // Writes axis1_rate_/axis2_rate_ under rate_mutex_ and returns the rates via
    // out parameters.  Returns false (and sets the ERROR state) when the result
    // is non-finite (zenith singularity / NaN).
    bool computeMountFrameRates(config::TrackingMode mode,
                                double custom_rate_ra_arcsec_s,
                                double custom_rate_dec_arcsec_s,
                                double& out_rate1, double& out_rate2) {
        const bool casual = (config_.mount_config.mount_type == config::MountType::CASUAL);
        const double ha_gear_local = config_.mount_config.ha_axis_params.gear_ratio;
        const double dec_gear_local = config_.mount_config.dec_axis_params.gear_ratio;
        core::TrackingRates rates = trackingRatesFor(
            mode,
            axis1_position_ / ha_gear_local,
            axis2_position_ / dec_gear_local,
            custom_rate_ra_arcsec_s, custom_rate_dec_arcsec_s);

        // ── ALT_AZ zenith-zone rate guard ─────────────────────────────
        // Near the zenith the azimuth rate diverges as 1/cos(alt).  Bound the
        // azimuth-like axis2 rate so the drive is never commanded to chase an
        // unbounded velocity; the closed-loop absolute target re-acquires the
        // object after the zenith passage.
        const bool alt_az_like =
            config_.mount_config.mount_type == config::MountType::ALT_AZ ||
            (config_.mount_config.mount_type == config::MountType::CASUAL &&
             config_.mount_config.axis_convention != config::AxisConvention::EQUATORIAL_LIKE);
        if (alt_az_like) {
            const double alt_tel = axis1_position_ / ha_gear_local;
            constexpr double ZENITH_ZONE_DEG = 85.0;
            if (alt_tel > ZENITH_ZONE_DEG) {
                const double zenith_rate_cap =
                    trackingRateCap(0.004178074 * std::max(dec_gear_local, 1.0)) * 4.0;
                if (std::abs(rates.axis2) > zenith_rate_cap) {
                    rates.axis2 = std::copysign(zenith_rate_cap, rates.axis2);
                }
            }
        }

        {
            std::lock_guard<std::shared_mutex> rate_lock(*rate_mutex_);
            axis1_rate_ = rates.axis1;
            axis2_rate_ = rates.axis2;
            out_rate1 = axis1_rate_;
            out_rate2 = axis2_rate_;
        }

        if (!std::isfinite(out_rate1) || !std::isfinite(out_rate2) ||
            !std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
            MOUNT_LOG_ERROR("Non-finite {} tracking state: rate1={}, rate2={}, "
                     "axis1={}°, axis2={}°",
                     casual ? "CASUAL" : "ALT_AZ", out_rate1, out_rate2,
                     axis1_position_, axis2_position_);
            state_ = MountStatus::State::ERROR;
            error_message_ = casual ? "Numerical error: NaN/Inf in CASUAL tracking state"
                                    : "Numerical error: NaN/Inf in Alt-Az tracking state";
            return false;
        }
        return true;
    }

    // (computeAltAzRates + computeCasualRates merged into computeMountFrameRates
    //  above — ALT_AZ is the identity-rotation special case of CASUAL.)

    // Compute the meridian-flip targets (servo degrees) as the current physical
    // position plus a shortest-path delta to the opposite pier side.  Must be
    // called with state_mutex_ held.
    //
    // Two failure modes of the previous implementation are fixed here:
    //  1. the HA target was ALWAYS current+180°, so the multi-turn winding grew
    //     by half a turn per flip and four flips exhausted the ±360° budget
    //     (~2 days).  The rotation direction is now chosen towards zero, which
    //     keeps the winding oscillating inside ±180° indefinitely;
    //  2. the target was never validated.  The 2026-11-21 flip commanded
    //     HA=3 633 565° and Dec=132.7° (28 revolutions away and outside the
    //     ±95° Dec range) and timed out into ERROR.  Every target is now checked
    //     against the configured soft limits and reported through
    //     flip_targets_valid_; callers must not start the slew when it is false.
    void computeFlipTargets() {
        const double ha_gear = haGear();
        const double dec_gear = decGear();

        // HA flip: rotate 180° towards zero winding (see note above).
        const double cur_ha_hours = axis1_position_ / (ha_gear * 15.0);
        const double half_turn_hours = (cur_ha_hours >= 0.0) ? -12.0 : 12.0;
        flip_ha_target_ = (cur_ha_hours + half_turn_hours) * 15.0 * ha_gear - home_offset_axis1_;

        // Dec flip: complement (180° - Dec) on the folded telescope Dec, then
        // resolved to the equivalent nearest the current physical Dec position.
        // The fold is the canonical one (foldDecLike: [-90°, +90°]) — the raw
        // axis reading may be in the "over the pole" branch (raw = 180° - Dec),
        // which must not leak into the flip math or its validation.
        const double cur_dec_tel = axis2_position_ / dec_gear;
        const double folded_dec = foldDecLike(cur_dec_tel);
        const double flipped_dec_tel =
            flipDecAxisValue(folded_dec, config_.safety_config.meridian_flip_dec_mode);

        double dec_delta = flipped_dec_tel - folded_dec;
        const double full_turn_dec = 360.0;
        dec_delta = std::fmod(dec_delta, full_turn_dec);
        if (dec_delta > full_turn_dec / 2.0) dec_delta -= full_turn_dec;
        else if (dec_delta < -full_turn_dec / 2.0) dec_delta += full_turn_dec;
        flip_dec_target_ = (cur_dec_tel + dec_delta) * dec_gear - home_offset_axis2_;

        // --- Validate the commanded target (telescope degrees) ---
        // flip_*_target_ are stored in RAW servo degrees (home offset already
        // subtracted: target = telescope*gear - home_offset), exactly like
        // axis*_target_.  Add the home offset back before dividing by the gear
        // ratio so the soft-limit check compares against the actual TELESCOPE
        // coordinate.  Validating the raw value rejected valid flips whenever
        // home_offset_axis* is large (e.g. after Home/Sync anchored to a drive
        // counter that was never zeroed), producing bogus "HA=11578°, Dec=-582°"
        // values and flooding the log on every tracking iteration.
        const double target_winding_axis1 =
            (flip_ha_target_ + home_offset_axis1_) / ha_gear;
        const double target_winding_axis2_raw =
            (flip_dec_target_ + home_offset_axis2_) / dec_gear;
        // P0-1: the raw Dec reading can sit in the "over the pole" branch
        // (raw = 180° - Dec), so negative declinations read > 180° and used to
        // exceed max_winding_axis2 (180°) — every flip for Dec < 0 in that
        // branch was rejected.  Compare the canonical (folded) declination for
        // unchanged/negate modes; "complement" keeps the raw reading as
        // documented (pair it with a wider soft_limit_axis2).
        const double target_winding_axis2 =
            (config_.safety_config.meridian_flip_dec_mode == "complement")
                ? target_winding_axis2_raw
                : foldDecLike(target_winding_axis2_raw);

        // Dec is validated on the CANONICAL (folded) declination produced by
        // flipDecAxisValue(): the raw axis reading can be in the "over the pole"
        // branch (raw = 180° - Dec, e.g. 124.07° ≡ +55.93°) and validating the raw
        // value rejected valid flips.  "complement" mode deliberately yields a
        // value outside ±90° (pair it with soft_limit_axis2 covering e.g. [-5°, 185°]).
        const SoftLimitPolicy flip_policy =
            softLimitPolicyFor(config_.mount_config.mount_type,
                               config_.mount_config.axis_convention);
        const bool limits_on = config_.safety_config.soft_limits_enabled;
        const bool finite = std::isfinite(target_winding_axis1) &&
                            std::isfinite(target_winding_axis2) &&
                            std::isfinite(flipped_dec_tel);
        const bool ha_ok = !limits_on ||
            (target_winding_axis1 >= config_.safety_config.soft_limit_axis1_min - 1e-9 &&
             target_winding_axis1 <= config_.safety_config.soft_limit_axis1_max + 1e-9);
        const bool dec_ok = !limits_on || !flip_policy.limit_axis2 ||
            (flipped_dec_tel >= config_.safety_config.soft_limit_axis2_min - 1e-9 &&
             flipped_dec_tel <= config_.safety_config.soft_limit_axis2_max + 1e-9);

        // Winding limits (rotation from Home, telescope frame).  The flip target
        // must land inside the configured acceptable winding for BOTH axes,
        // otherwise the 180° move would just wind the axis further (e.g. a
        // too-tight max_winding_axis1 < 90° cannot be satisfied by a 180° flip).
        const double max_winding_axis1 =
            (config_.safety_config.max_winding_axis1_degrees > 0.0)
                ? config_.safety_config.max_winding_axis1_degrees : 180.0;
        const double max_winding_axis2 =
            (config_.safety_config.max_winding_axis2_degrees > 0.0)
                ? config_.safety_config.max_winding_axis2_degrees : 180.0;
        const bool winding_ok =
            std::abs(target_winding_axis1) <= max_winding_axis1 + 1e-9 &&
            std::abs(target_winding_axis2) <= max_winding_axis2 + 1e-9;

        flip_targets_valid_ = finite && ha_ok && dec_ok && winding_ok;
        if (!flip_targets_valid_) {
            // Throttle: computeFlipTargets() can run on every tracking iteration
            // while a flip stays unarmable (the HA winding keeps growing), so log
            // at most once per 30 s instead of flooding the log / UI.
            const auto now_reject = std::chrono::steady_clock::now();
            const bool reject_due =
                (last_flip_target_reject_warn_ == std::chrono::steady_clock::time_point{}) ||
                (std::chrono::duration<double>(now_reject - last_flip_target_reject_warn_).count() >= 30.0);
            if (reject_due) {
                last_flip_target_reject_warn_ = now_reject;
                MOUNT_LOG_WARN("Meridian flip target rejected: HA={:.2f}°, Dec={:.2f}° (telescope) "
                               "outside the allowed range (axis1 [{:.1f}, {:.1f}]°, "
                               "axis2 [{:.1f}, {:.1f}]°, limits_enabled={}; "
                               "target winding=({:.1f}°, {:.1f}°), winding limits=({:.1f}°, {:.1f}°))",
                               target_winding_axis1, target_winding_axis2,
                               config_.safety_config.soft_limit_axis1_min,
                               config_.safety_config.soft_limit_axis1_max,
                               config_.safety_config.soft_limit_axis2_min,
                               config_.safety_config.soft_limit_axis2_max,
                               limits_on,
                               target_winding_axis1, target_winding_axis2,
                               max_winding_axis1, max_winding_axis2);
            }
        }
    }
    // Background slew monitor: polls the drives until both axes reach the target
    // (or the slew is cancelled/times out).  Runs in the work thread.
    void runSlewMonitor(double slew_timeout_s) {
        // Poll CANopen axes until both reach target (or slewing is cancelled)
        const int POLL_MS = config_.tracking_config.controller_poll_ms;
        const double POSITION_TOLERANCE_DEG = config_.mount_config.position_tolerance;
        
        // Slew watchdog state (captured once at thread start).
        const auto slew_start = std::chrono::steady_clock::now();
        const bool has_hardware = (hal_axis1_motor_ && hal_axis2_motor_);
        
        // Simulated timeout tracking - declared OUTSIDE the while loop
        // to persist across iterations (Fix 3: timeout was broken by re-initializing each loop)
        const int SIM_TIMEOUT_MS = 60000; // 60s max simulated slew
        int sim_elapsed_ms = 0;
        // Number of consecutive polls both drives must report "target
        // reached" before the slew is considered complete. See the HAL
        // branch below for why a single poll is not sufficient.
        const int SETTLE_POLLS = 5;
        const int NO_MOTION_TIMEOUT_POLLS = 40;
        int reached_polls = 0;
        int stopped_polls = 0;
        bool motion_observed = false;
        const int MAX_VERIFY_RETRIES = 3;
        int verify_retries = 0;
        
        while (true) {
            // Check if slewing was cancelled
            {
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                if (state_ != MountStatus::State::SLEWING) break;
            }
            
            bool reached = true;
            
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                // HAL path: poll MotorControl::targetReached().
                // The MF7025v2 HAL clears its velocity cache in setPosition()
                // and reports targetReached()=true on the very first poll,
                // before the drives have actually started moving. Requiring
                // SETTLE_POLLS consecutive "reached" polls prevents the slew
                // monitor from declaring completion at t≈0 and letting an
                // INDI client (which starts tracking on slew completion)
                // stop the drives mid-slew — the classic "only one axis
                // moved" symptom.
                try {
                    if (hal_axis1_motor_->targetReached() &&
                        hal_axis2_motor_->targetReached()) {
                        stopped_polls++;
                        if (motion_observed) reached_polls++;
                    } else {
                        motion_observed = true;
                        stopped_polls = 0;
                        reached_polls = 0;
                    }
                    reached = (motion_observed && reached_polls >= SETTLE_POLLS) ||
                              (!motion_observed && stopped_polls >= NO_MOTION_TIMEOUT_POLLS);
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("HAL motor error during slew: {}", e.what());
                    reached_polls = 0;
                    stopped_polls = 0;
                    reached = false;
                }
                // Detect a drive fault during the slew.  The tracking loop
                // (which normally logs drive faults) is stopped while slewing,
                // so a following-error here would otherwise stall the mount
                // silently until the slew watchdog times out (~2 min).  Abort
                // immediately with the drive's fault detail.
                try {
                    const bool fault1 = hal_axis1_motor_->inErrorState();
                    const bool fault2 = hal_axis2_motor_->inErrorState();
                    if (fault1 || fault2) {
                        MOUNT_LOG_ERROR("Drive fault during slew (axis1={} axis2={}) — aborting slew.",
                                        fault1 ? hal_axis1_motor_->getErrorString() : "ok",
                                        fault2 ? hal_axis2_motor_->getErrorString() : "ok");
                        {
                            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                            state_ = MountStatus::State::ERROR;
                            error_message_ = "Drive fault during slew";
                        }
                        break;
                    }
                } catch (const std::exception& e) {
                    MOUNT_LOG_WARN("Drive fault check failed during slew: {}", e.what());
                }
            } else {
                // Simulated: update positions gradually with timeout
                sim_elapsed_ms += POLL_MS;
                
                std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                
                // Evaluate soft limits and get rate scaling factor for deceleration zone
                double rate_factor = evaluateSoftLimits(axis1_position_, axis2_position_);
                
                // Check for hard limit violation during slew (unified policy:
                // the periodic azimuth-like axis2 is not limited for ALT_AZ/CASUAL).
                if (config_.safety_config.soft_limits_enabled) {
                    const SoftLimitPolicy sl_policy =
                        softLimitPolicyFor(config_.mount_config.mount_type,
                                           config_.mount_config.axis_convention);
                    bool limit_violation = (soft_limit_distance_axis1_ < 0.0) ||
                        (sl_policy.limit_axis2 && soft_limit_distance_axis2_ < 0.0);
                    if (limit_violation) {
                        MOUNT_LOG_ERROR("Slew aborted: soft limit exceeded: axis1={:.1f}°, axis2={:.1f}°",
                                 axis1_position_, axis2_position_);
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Slew aborted due to soft limit violation";
                        break;
                    }
                }
                
                // Log warning when in deceleration zone during slew
                if (config_.safety_config.soft_limits_enabled && soft_limit_deceleration_active_) {
                    MOUNT_LOG_WARN("Slew deceleration active: {}", soft_limit_warning_message_);
                }
                
                // Check hardware safety limits via HAL SafetyMonitor during slew
                if (hal_safety_monitor_) {
                    try {
                        auto safety_status = hal_safety_monitor_->getStatus();
                        if (safety_status.overall_state == hal::SafetyStatus::State::EMERGENCY_STOP ||
                            safety_status.overall_state == hal::SafetyStatus::State::ERROR) {
                            MOUNT_LOG_ERROR("HAL safety monitor triggered during slew: state={}",
                                     safety_status.getStateString());
                            state_ = MountStatus::State::ERROR;
                            error_message_ = "HAL safety monitor: " + safety_status.getStateString();
                            break;
                        }
                        hal_safety_monitor_->checkLimits(0);
                        hal_safety_monitor_->checkLimits(1);
                    } catch (const std::exception& e) {
                        MOUNT_LOG_WARN("HAL safety monitor error during slew: {}", e.what());
                    }
                }
                
                double d1 = axis1_target_ - axis1_position_;
                double d2 = axis2_target_ - axis2_position_;
                double step = 1.0 * rate_factor;  // Scale step in deceleration zone
                
                if (std::abs(d1) > POSITION_TOLERANCE_DEG) {
                    axis1_position_ += std::copysign(std::min(step, std::abs(d1)), d1);
                    reached = false;
                } else {
                    axis1_position_ = axis1_target_;
                }
                
                if (std::abs(d2) > POSITION_TOLERANCE_DEG) {
                    axis2_position_ += std::copysign(std::min(step, std::abs(d2)), d2);
                    reached = false;
                } else {
                    axis2_position_ = axis2_target_;
                }
                
                // Force completion on timeout to avoid thread hang
                if (sim_elapsed_ms >= SIM_TIMEOUT_MS) {
                    axis1_position_ = axis1_target_;
                    axis2_position_ = axis2_target_;
                    reached = true;
                }
                
                // Keep raw_servo positions in sync so getStatus() reports
                // correct telescope positions (raw_servo / gear_ratio).
                raw_servo_axis1_position_ = axis1_position_;
                raw_servo_axis2_position_ = axis2_position_;
            }
            
            // Slew watchdog — prevents infinite polling on real hardware if the
            // mount never reaches the target.  Transitions to ERROR so the
            // monitoring thread terminates and subsequent operations can proceed.
            if (!reached && has_hardware && slew_timeout_s > 0.0) {
                double elapsed_s = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - slew_start).count();
                if (elapsed_s > slew_timeout_s) {
                    double t1 = 0.0, t2 = 0.0, p1 = 0.0, p2 = 0.0;
                    {
                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                        t1 = axis1_target_; t2 = axis2_target_;
                        p1 = axis1_position_; p2 = axis2_position_;
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Slew timed out after " +
                                         std::to_string(static_cast<int>(elapsed_s)) + "s";
                    }
                    MOUNT_LOG_ERROR("Slew timeout after {:.1f}s: axis1 target {:.2f}° pos {:.2f}°, "
                                    "axis2 target {:.2f}° pos {:.2f}°",
                                    elapsed_s, t1, p1, t2, p2);
                    // Halt the drives — in position mode the mount would otherwise
                    // keep moving toward the unreachable target after the timeout.
                    if (hal_axis1_motor_ && hal_axis2_motor_) {
                        try {
                            hal_axis1_motor_->stop();
                            hal_axis2_motor_->stop();
                        } catch (const std::exception& e) {
                            MOUNT_LOG_WARN("HAL motor stop failed after slew timeout: {}", e.what());
                        }
                    }
                    break;
                }
            }
            
            if (reached) {
                // Verify with the drive's measured position before declaring
                // completion. The velocity-based targetReached() cannot tell
                // "stopped at target" from "never moved", so re-issue the
                // target for any axis that is still far away (bounded retries).
                bool retried = false;
                if (hal_axis1_motor_ && hal_axis2_motor_) {
                    // Post-slew verification must never be tighter than the
                    // slew's own acceptance tolerance.  The configured
                    // slew_verify_tolerance_servo_deg is a servo-degree floor,
                    // while position_tolerance is in telescope degrees and must
                    // be scaled by each axis' gear ratio.  Without the max(),
                    // the default 10°-servo verify window is ~3.6× tighter than
                    // position_tolerance=0.1° × 360:1 gear, so a slew that had
                    // legitimately settled within tolerance was re-issued at max
                    // slew rate — the extra nudge on the axis that finished
                    // last (usually RA/HA).
                    const double verify_tol_floor =
                        config_.mount_config.slew_verify_tolerance_servo_deg;
                    const double tol_axis1 = std::max(
                        verify_tol_floor,
                        config_.mount_config.position_tolerance * haGear());
                    const double tol_axis2 = std::max(
                        verify_tol_floor,
                        config_.mount_config.position_tolerance * decGear());
                    const double pos0 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
                    const double pos1 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
                    const bool axis1_ok = std::abs(pos0 - axis1_target_) <= tol_axis1;
                    const bool axis2_ok = std::abs(pos1 - axis2_target_) <= tol_axis2;
                    if ((!axis1_ok || !axis2_ok) && verify_retries < MAX_VERIFY_RETRIES) {
                        verify_retries++;
                        retried = true;
                        // Use the tracking acceleration (not the slew acceleration)
                        // for the verify re-issue: this is a small corrective nudge
                        // around the acceptance tolerance, and the full slew
                        // acceleration made the settled axis overshoot and oscillate.
                        const double acc = config_.mount_config.tracking_acceleration;
                        try {
                            // Bounded re-issue with exact-stop velocity: the nudge must
                            // be able to decelerate to a full stop within the residual,
                            // otherwise the drive overshoots and oscillates.  Peak
                            // velocity for a triangular profile is sqrt(accel*residual);
                            // residual*2 made the settled axis (usually RA) overshoot
                            // by up to half a motor revolution.
                            if (!axis1_ok) {
                                const double residual1 = std::abs(pos0 - axis1_target_);
                                const double vel1 = std::max(1.0,
                                    exactStopVelocity(residual1, acc,
                                                      config_.mount_config.max_slew_rate));
                                hal_axis1_motor_->setPosition(axis1_target_, vel1, acc);
                            }
                            if (!axis2_ok) {
                                const double residual2 = std::abs(pos1 - axis2_target_);
                                const double vel2 = std::max(1.0,
                                    exactStopVelocity(residual2, acc,
                                                      config_.mount_config.max_slew_rate));
                                hal_axis2_motor_->setPosition(axis2_target_, vel2, acc);
                            }
                        } catch (const std::exception& e) {
                            MOUNT_LOG_WARN("HAL motor re-issue failed during slew verification: {}", e.what());
                        }
                        reached_polls = 0;
                        stopped_polls = 0;
                        motion_observed = false;
                    }
                    {
                        std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                        axis1_position_ = pos0 + home_offset_axis1_;
                        axis2_position_ = pos1 + home_offset_axis2_;
                        raw_servo_axis1_position_ = axis1_position_;
                        raw_servo_axis2_position_ = axis2_position_;
                    }
                }
                if (!retried) {
                    std::lock_guard<std::shared_mutex> lock(*state_mutex_);
                    if (state_ == MountStatus::State::SLEWING) {
                        axis1_rate_ = 0.0;
                        axis2_rate_ = 0.0;
                        state_ = MountStatus::State::IDLE;
                    }
                    break;
                }
            }
            
            std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));
        }
        
        // Capture state after while-loop for callback invocation outside lock.
        MountStatus::State exit_state;
        std::string exit_error;
        {
            std::lock_guard<std::shared_mutex> lock(*state_mutex_);
            exit_state = state_;
            exit_error = error_message_;
        }
        if (exit_state == MountStatus::State::ERROR) {
            notifyError(exit_error);
            notifyStatusChanged();
        } else if (exit_state == MountStatus::State::IDLE) {
            notifyStatusChanged();
        }

    }

    // Apply nutation/TPoint/refraction corrections for EQUATORIAL mounts during
    // tracking.  Mutates axis1_position_/axis2_position_ and the delta-tracking
    // state.  Returns false (and sets the ERROR state) on non-finite results.
    bool applyEquatorialCorrections(double snap_temperature) {
        double jd = core::AstronomicalCalculations::getCurrentJulianDate();
        double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
        
        // Current HA in telescope hours. axis1_position_ is in servo degrees;
        // divide by gear_ratio to get telescope degrees, then by 15 to get hours.
        const double ha_gear_eq = haGear();
        double ha_hours = axis1_position_ / 15.0 / ha_gear_eq;
        
        // Guard against non-finite HA (NaN/Inf) before the normalisation
        // while-loops below. While NaN comparisons with < / >= return false
        // (so no infinite loop), the silent propagation would corrupt all
        // subsequent calculations (nutation, TPoint, meridian flip).
        if (!std::isfinite(ha_hours) || !std::isfinite(axis2_position_)) {
            MOUNT_LOG_ERROR("Non-finite position before HA/RA normalisation: "
                     "axis1={}, axis2={}", axis1_position_, axis2_position_);
            state_ = MountStatus::State::ERROR;
            error_message_ = "Numerical error: NaN/Inf in axis position before RA normalisation";
            return false;
        }
        
        double current_ra = lst - ha_hours;
        // Normalize RA to [0, 24) using fmod for O(1) safety
        // (while-loops are correct for finite values but fmod is
        //  inherently bounded and cannot infinite-loop)
        current_ra = std::fmod(current_ra, 24.0);
        if (current_ra < 0.0) current_ra += 24.0;
        // Snapshot both axes BEFORE the nutation deltas are applied below, so
        // the TPoint model sees a single consistent (pre-nutation) encoder
        // frame.  Previously dec_for_tp was read after nutation had already
        // shifted axis2_position_, mixing pre/post-nutation frames in one
        // applyCorrections() call (small systematic bias).
        const double axis1_for_tp = axis1_position_;
        const double axis2_for_tp = axis2_position_;
        
        // Apply nutation to get apparent RA.
        // Normalize Dec to [-90, 90] for nutation calculation.
        // After a meridian flip, Dec = 180° - original_Dec which may exceed 90°.
        // Passing Dec > 90° to the spherical transform causes RA to shift by 12h,
        // producing an invalid ~180° correction to axis1_position_.
        // axis2_position_ is in servo degrees; convert to telescope
        // degrees for the nutation calculation (SOFA expects degrees on sky,
        // not raw servo-position units).
        const double dec_gear_eq_nut = decGear();
        double dec_for_nutation = axis2_position_ / dec_gear_eq_nut;
        if (dec_for_nutation > 90.0) {
            dec_for_nutation = 180.0 - dec_for_nutation;
        } else if (dec_for_nutation < -90.0) {
            dec_for_nutation = -180.0 - dec_for_nutation;
        }

        // Guard against polar singularity: at |Dec| ≈ 90° the RA
        // coordinate is undefined. The SOFA spherical↔Cartesian transforms
        // produce an arbitrary RA when the input vector aligns with the
        // pole, and the RA difference (app_ra − current_ra) can jump to
        // ±12h, injecting a spurious ~180° correction into axis1_position_.
        // Nutation at the pole is physically irrelevant (the pole is the
        // pole regardless of nutation), so skip the RA correction when
        // the mount is within 0.1° of the celestial pole.
        constexpr double NUTATION_POLE_GUARD_DEG = 0.1;
        double nutation_correction_axis1 = 0.0;
        double nutation_correction_axis2 = 0.0;
        if (std::abs(dec_for_nutation) < (90.0 - NUTATION_POLE_GUARD_DEG)) {
            auto [app_ra, app_dec] = astro_calc_->applyNutation(current_ra, dec_for_nutation, jd);

            // The nutation difference in RA (hours) translates to a HA position correction.
            // Convert telescope degrees -> servo degrees by multiplying by gear_ratio.
            double ra_correction_hours = app_ra - current_ra;
            // Normalize to [-12, 12] hours
            if (ra_correction_hours > 12.0) ra_correction_hours -= 24.0;
            if (ra_correction_hours < -12.0) ra_correction_hours += 24.0;
            nutation_correction_axis1 = ra_correction_hours * 15.0 * ha_gear_eq;
            // Dec nutation component (telescope deg -> servo deg).  Sub-arcsecond
            // scale, but completes the correction on both axes.
            nutation_correction_axis2 = (app_dec - dec_for_nutation) * dec_gear_eq_nut;
        }
        // Apply only the DELTA (change from last iteration) to prevent
        // cumulative correction accumulation (E1 fix).
        double nutation_delta1 = corrections_primed_
            ? (nutation_correction_axis1 - last_nutation_correction_axis1_) : 0.0;
        double nutation_delta2 = corrections_primed_
            ? (nutation_correction_axis2 - last_nutation_correction_axis2_) : 0.0;
        axis1_position_ += nutation_delta1;
        axis2_position_ += nutation_delta2;
        accumulated_correction_axis1_ += nutation_delta1;
        accumulated_correction_axis2_ += nutation_delta2;
        last_nutation_correction_axis1_ = nutation_correction_axis1;
        last_nutation_correction_axis2_ = nutation_correction_axis2;

        // Guard against NaN propagation from nutation calculation.
        // If either axis becomes non-finite, transition to ERROR immediately
        // rather than letting NaN propagate through the tracking loop (where it
        // would defeat the HA normalisation while-loop guards).
        if (!std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
            MOUNT_LOG_ERROR("Nutation correction produced non-finite position: "
                     "axis1={}, axis2={}", axis1_position_, axis2_position_);
            state_ = MountStatus::State::ERROR;
            error_message_ = "Numerical error: NaN/Inf after nutation correction";
            return false;
        }
        
        // Apply TPOINT corrections to the mount position during tracking.
        // The fitted model maps mount encoder positions (HA, Dec) to on-sky
        // corrections (ΔRA, ΔDec). applyCorrections() uses the model to compute
        // the actual sky position given the current mount HA/Dec, and we apply
        // the difference back to the mount axes to compensate.
        if (tpoint_calibrated_) {
            // Convert servo degrees to telescope units for TPoint model.
            // applyCorrections() expects mount_ha in telescope hours and
            // mount_dec in telescope degrees.
            const double ha_gear_tp = haGear();
            const double dec_gear_tp = decGear();
            double ha_for_tp = axis1_for_tp / 15.0 / ha_gear_tp;  // pre-nutation servo deg -> telescope hours
            double dec_for_tp = axis2_for_tp / dec_gear_tp;           // pre-nutation servo deg → telescope deg
            // Pass snapshotted temperature for thermal compensation in
            // axis_nonperp_temp_coeff, temp_flexure_coeff, temp_encoder_coeff,
            // and axis physical corrections (backlash_temp_coeff, expansion_coeff,
            // temp_gear_error_coeff). load_torque defaults to 0.0 when unavailable.
            auto [corrected_ra, corrected_dec] = tpoint_model_->applyCorrections(
                current_ra, dec_for_nutation, ha_for_tp, dec_for_tp,
                snap_temperature);
            
            // The difference between corrected and current RA gives the TPOINT
            // correction needed for the HA axis (in degrees via hours conversion)
            double tp_ra_correction_hours = corrected_ra - current_ra;
            if (tp_ra_correction_hours > 12.0) tp_ra_correction_hours -= 24.0;
            if (tp_ra_correction_hours < -12.0) tp_ra_correction_hours += 24.0;
            // Convert telescope degrees → servo degrees
            // (dec_gear_tp and ha_gear_tp already defined above)
            double tp_correction_axis1 = tp_ra_correction_hours * 15.0 * ha_gear_eq;
            double tp_correction_axis2 = (corrected_dec - dec_for_tp) * dec_gear_tp;
            
            // Apply only the DELTA to prevent cumulative correction (E1 fix)
            double tp_delta1 = corrections_primed_
                ? (tp_correction_axis1 - last_tpoint_correction_axis1_) : 0.0;
            double tp_delta2 = corrections_primed_
                ? (tp_correction_axis2 - last_tpoint_correction_axis2_) : 0.0;
            axis1_position_ += tp_delta1;
            axis2_position_ += tp_delta2;
            accumulated_correction_axis1_ += tp_delta1;
            accumulated_correction_axis2_ += tp_delta2;
            last_tpoint_correction_axis1_ = tp_correction_axis1;
            last_tpoint_correction_axis2_ = tp_correction_axis2;
            
            // Guard against NaN propagation from TPoint corrections.
            // Non-finite values would break the soft limit evaluation and
            // all subsequent calculations, so fail fast and log the state.
            if (!std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
                MOUNT_LOG_ERROR("TPOINT correction produced non-finite position: "
                         "axis1={}, axis2={}", axis1_position_, axis2_position_);
                state_ = MountStatus::State::ERROR;
                error_message_ = "Numerical error: NaN/Inf in axis position after TPoint correction";
                return false;
            }
        }
        
        // ---- Atmospheric refraction correction ----
        // Refraction lifts celestial objects and varies continuously with
        // altitude.  Track the correction state every iteration so a horizon
        // transition never leaves a stale baseline that later injects a jump.
        if (config_.safety_config.enable_refraction_correction) {
            double jd = core::AstronomicalCalculations::getCurrentJulianDate();
            double lst = core::AstronomicalCalculations::calculateLST(jd, config_.mount_config.longitude);
            const double ha_gear_ref = haGear();
            double ha_hours = axis1_position_ / 15.0 / ha_gear_ref;
            double current_ra = lst - ha_hours;
            current_ra = std::fmod(current_ra, 24.0);
            if (current_ra < 0.0) current_ra += 24.0;

            const double dec_gear_ref = decGear();
            auto [alt_true, az] = astro_calc_->equatorialToHorizontal(
                current_ra, axis2_position_ / dec_gear_ref, jd, false);

            // Refraction is only valid above the horizon; mask it below a safe
            // altitude so the steep model gradient cannot inject jitter.  Apply
            // hysteresis so the mask does not flutter on/off while the object
            // hovers near the horizon boundary.
            constexpr double REFR_MASK_OFF_DEG = -5.0;   // mask when at/below this altitude
            constexpr double REFR_MASK_ON_DEG  = -3.0;   // unmask when above this altitude
            if (alt_true <= REFR_MASK_OFF_DEG) {
                refraction_masked_ = true;
            } else if (alt_true > REFR_MASK_ON_DEG) {
                refraction_masked_ = false;
            }
            double refraction_deg = 0.0;
            if (!refraction_masked_) {
                refraction_deg = astro_calc_->applyAtmosphericRefraction(alt_true, az, jd);
                if (!std::isfinite(refraction_deg) || refraction_deg < 0.0) {
                    refraction_deg = 0.0;
                }
            }

            double refr_correction_axis1 = 0.0;
            double refr_correction_axis2 = 0.0;
            if (refraction_deg > 0.0) {
                double alt_app = alt_true + refraction_deg;
                auto [ra_refracted, dec_refracted] = astro_calc_->horizontalToEquatorial(
                    alt_app, az, jd, false);

                double ra_correction_hours = ra_refracted - current_ra;
                if (ra_correction_hours > 12.0) ra_correction_hours -= 24.0;
                if (ra_correction_hours < -12.0) ra_correction_hours += 24.0;

                // Clamp the RA refraction contribution: it is arcminute-scale
                // above a few degrees of altitude; larger values are numerical
                // artefacts near the horizon.
                constexpr double MAX_REFR_RA_TEL_DEG = 1.0;
                double ra_tel_deg = ra_correction_hours * 15.0;
                ra_tel_deg = std::clamp(ra_tel_deg, -MAX_REFR_RA_TEL_DEG, MAX_REFR_RA_TEL_DEG);
                ra_correction_hours = ra_tel_deg / 15.0;

                refr_correction_axis1 = ra_correction_hours * 15.0 * ha_gear_eq;

                double dec_correction = (dec_refracted - (axis2_position_ / dec_gear_ref));
                dec_correction = std::clamp(dec_correction, -0.5, 0.5);
                refr_correction_axis2 = dec_correction * dec_gear_ref;
            }

            // Always apply the delta and update the baseline so the correction
            // state stays continuous across horizon transitions.
            double refr_delta1 = corrections_primed_
                ? (refr_correction_axis1 - last_refraction_correction_axis1_) : 0.0;
            double refr_delta2 = corrections_primed_
                ? (refr_correction_axis2 - last_refraction_correction_axis2_) : 0.0;
            axis1_position_ += refr_delta1;
            axis2_position_ += refr_delta2;
            accumulated_correction_axis1_ += refr_delta1;
            accumulated_correction_axis2_ += refr_delta2;
            last_refraction_correction_axis1_ = refr_correction_axis1;
            last_refraction_correction_axis2_ = refr_correction_axis2;

            if (!std::isfinite(axis1_position_) || !std::isfinite(axis2_position_)) {
                MOUNT_LOG_ERROR("Refraction correction produced non-finite position: "
                         "axis1={}, axis2={}, refraction={:.4f}°",
                         axis1_position_, axis2_position_, refraction_deg);
                state_ = MountStatus::State::ERROR;
                error_message_ = "Numerical error: NaN/Inf after refraction correction";
                return false;
            }
        }
        // Apply internal PEC correction (periodic gear/worm error) as a delta on
        // the RA axis. The provider returns the correction to APPLY in arcsec
        // (sign already flipped relative to the measured error). Disabled by
        // default (PEC config "apply_correction") so it must be explicitly enabled.
        if (pec_correction_provider_) {
            const double telescope_axis1 = axis1_position_ / ha_gear_eq;
            const double pec_arcsec = pec_correction_provider_(telescope_axis1);
            if (std::isfinite(pec_arcsec) && pec_arcsec != 0.0) {
                const double pec_servo_deg = pec_arcsec / 3600.0 * ha_gear_eq;
                const double pec_delta = corrections_primed_
                    ? (pec_servo_deg - last_pec_correction_axis1_) : 0.0;
                axis1_position_ += pec_delta;
                accumulated_correction_axis1_ += pec_delta;
                last_pec_correction_axis1_ = pec_servo_deg;
                if (!std::isfinite(axis1_position_)) {
                    MOUNT_LOG_ERROR("PEC correction produced non-finite position: "
                             "axis1={}, pec={:.4f} arcsec",
                             axis1_position_, pec_arcsec);
                    state_ = MountStatus::State::ERROR;
                    error_message_ = "Numerical error: NaN/Inf after PEC correction";
                    return false;
                }
            } else {
                last_pec_correction_axis1_ = 0.0;
            }
        }
        corrections_primed_ = true;
        return true;
    }

    // Reads the actual home-offset-adjusted servo positions of both axes from
    // the HAL motors.  Must be called OUTSIDE state_mutex_ — the underlying
    // CANopen reads can block for up to ~1 s per axis on an unresponsive drive.
    // Returns false (with outputs set to 0.0) when a read is unavailable.
    bool readActualAxisPositions(double& out1, double& out2) {
        out1 = 0.0;
        out2 = 0.0;
        if (!hal_axis1_motor_ || !hal_axis2_motor_) return false;
        if (!hal_axis1_motor_->isEnabled() || !hal_axis2_motor_->isEnabled()) return false;

        // Perform the blocking CANopen reads OUTSIDE state_mutex_.
        double p1 = 0.0, p2 = 0.0;
        try {
            p1 = applyAxis1Inversion(hal_axis1_motor_->getActualPosition());
            p2 = applyAxis2Inversion(hal_axis2_motor_->getActualPosition());
        } catch (const std::exception& e) {
            MOUNT_LOG_DEBUG("readActualAxisPositions: {}", e.what());
            return false;
        }
        if (!std::isfinite(p1) || !std::isfinite(p2)) return false;

        // home_offset_* is written by Home() under state_mutex_; snapshot it
        // under the same lock to avoid a data race, then release before the
        // caller continues with other I/O work.
        double ho1 = 0.0, ho2 = 0.0;
        {
            std::shared_lock<std::shared_mutex> lock(*state_mutex_);
            ho1 = home_offset_axis1_;
            ho2 = home_offset_axis2_;
        }
        out1 = p1 + ho1;
        out2 = p2 + ho2;
        return true;
    }

    // True when the HAL reports the true absolute position (zero is a valid
    // position), as opposed to incremental encoders that report 0.0 as
    // "unknown" at startup.  MF7025V2 reads the absolute multi-turn angle
    // (0x92); SIMULATED holds an explicit simulated position.
    bool halPositionIsAuthoritative() const {
        return (hal_config_.type == hal::HALType::MF7025V2 ||
                hal_config_.type == hal::HALType::SIMULATED);
    }

    // True when the raw drive counter is a trustworthy source for the telescope
    // frame.  For incremental-encoder CANopen drives the counter is only
    // meaningful AFTER a successful Home (which zeroes the counter and sets the
    // home offset); before that the drive may report a large persisted
    // multi-turn value (e.g. the STM42M absolute multi-turn counter at
    // ~5,000 turns) that must NOT be adopted into axis*_position_/raw_servo —
    // doing so made the first Dec target land thousands of turns from the drive
    // and the mount ran away immediately after power-on.
    bool drivePositionIsTrusted() const {
        return halPositionIsAuthoritative() ||
               (config_.mount_config.encoders_absolute &&
                hal_axis1_encoder_ && hal_axis2_encoder_) ||
               homed_;
    }

    // True when an incremental-treated CANopen drive has not yet been Homed.
    // In that state the drive's persisted absolute multi-turn counter is not
    // zeroed, so any absolute move would send the axis thousands of turns away
    // from the physical position.  Motion must be rejected until home() zeroes
    // the counters and establishes home_offset.
    bool motionRequiresHome() const {
        return (hal_config_.type == hal::HALType::CANOPEN) &&
               !(config_.mount_config.encoders_absolute &&
                 hal_axis1_encoder_ && hal_axis2_encoder_) &&
               !homed_;
    }

    // Choose the physical Dec-axis target (telescope degrees) equivalent to the
    // requested astronomical Dec that is nearest to the current Dec axis
    // position.  Delegates to the free function in core/mount_coordinates.h so
    // the round-trip invariant is unit-testable.
    double resolveDecTarget(double dec, double current_dec_tel) const {
        return astro_mount::core::resolveDecTarget(dec, current_dec_tel);
    }

    // Fixed-point inversion of the TPOINT model for a requested sky position.
    //
    // Computes the mount HA (hours) and Dec (degrees, folded astronomical) whose
    // model-corrected sky position equals (ra, dec).  This replaces
    // TPointModel::predictMountPosition(), whose Newton iteration passes the
    // target as the *observed* position and therefore degenerates to HA≈0 for a
    // constant index-error model (the level-0/level-1 TPOINT fits) — which made
    // startTracking() command a high-speed slew to the meridian ("axes spin
    // after calibration" symptom).
    //
    // The model relation is: corrected_sky = applyCorrections(encoder_sky, mount)
    // where encoder_sky = (LST - HA, Dec).  We iterate
    //     HA  <- HA  + (corrected_ra - ra)
    //     Dec <- Dec + (dec - corrected_dec)
    // until convergence.  For an unfitted model applyCorrections() is the
    // identity, so the iteration simply returns the uncorrected geometric target.
    //
    // On any non-finite iteration, returns false and leaves the outputs at the
    // uncorrected geometric values so the caller can fall back safely.
    bool computeTPointMountTarget(double ra, double dec, double lst,
                                  double& out_ha_hours, double& out_dec_deg) {
        out_ha_hours = lst - ra;
        out_dec_deg = dec;
        if (!tpoint_model_ || !tpoint_calibrated_) {
            return true;
        }

        double ha = out_ha_hours;
        double enc_dec = out_dec_deg;
        bool converged = false;
        for (int i = 0; i < 8; ++i) {
            const double obs_ra = lst - ha;
            auto [sky_ra, sky_dec] = tpoint_model_->applyCorrections(
                obs_ra, enc_dec, ha, enc_dec);
            if (!std::isfinite(sky_ra) || !std::isfinite(sky_dec)) {
                out_ha_hours = lst - ra;
                out_dec_deg = dec;
                return false;
            }

            const double next_ha = ha + (sky_ra - ra);
            const double next_dec = enc_dec + (dec - sky_dec);
            if (std::abs(next_ha - ha) < 1e-9 &&
                std::abs(next_dec - enc_dec) < 1e-9) {
                ha = next_ha;
                enc_dec = next_dec;
                converged = true;
                break;
            }
            ha = next_ha;
            enc_dec = next_dec;
        }

        if (!converged || !std::isfinite(ha) || !std::isfinite(enc_dec)) {
            out_ha_hours = lst - ra;
            out_dec_deg = dec;
            return false;
        }
        out_ha_hours = ha;
        out_dec_deg = enc_dec;
        return true;
    }

    // Apply the configured per-axis direction inversion to the motor position
    // and velocity READBACK (getActualPosition/getActualVelocity).  The drives
    // on this mount report their position feedback with the opposite sign to
    // the true physical angle, so the readback is negated while the commanded
    // targets stay un-negated.  This keeps position tracking, slew verification
    // and RA/Dec display consistent with the true on-sky position.
    double applyAxis1Inversion(double value) const {
        return config_.mount_config.invert_axis1 ? -value : value;
    }
    double applyAxis2Inversion(double value) const {
        return config_.mount_config.invert_axis2 ? -value : value;
    }

    struct Measurement {
        double observed_ra;
        double observed_dec;
        double expected_ra;
        double expected_dec;
        double mount_ha;
        double mount_dec;
        double temperature;
        double pressure;
        double humidity;
        double proper_motion_ra;
        double proper_motion_dec;
        double parallax;
        double epoch;
        bool observed_is_absolute{false};  // observed_* comes from a plate solver
        std::chrono::system_clock::time_point timestamp;
    };
    
    MountStatus::State state_;
    double axis1_position_;             // Absolute servo motor degrees (unbounded; CANopen absolute positioning)
    double axis2_position_;             // Absolute servo motor degrees (unbounded; CANopen absolute positioning)
    double raw_servo_axis1_position_{0.0}; // Non-normalized (absolute) servo motor degrees
    double raw_servo_axis2_position_{0.0}; // Non-normalized (absolute) servo motor degrees
    double home_offset_axis1_{0.0};      // Position offset applied after Home (new_ref − drive_pos)
    double home_offset_axis2_{0.0};      // Position offset applied after Home (new_ref − drive_pos)
    double axis1_target_;
    double axis2_target_;
    double axis1_rate_;
    double axis2_rate_;
    double actual_axis1_rate_{0.0};      // Actual CANopen motor velocity [deg/s], updated by refreshPositions
    double actual_axis2_rate_{0.0};      // Actual CANopen motor velocity [deg/s], updated by refreshPositions
    bool axis_velocity_control_active_[2]{false, false};  // True when axis is in VELOCITY_CONTROL mode (manual joystick); prevents refreshPositions from overwriting zeroed rates with stale 0x606C data
    bool axis_position_control_active_[2]{false, false};  // True when axis is in POSITION_CONTROL mode (step/nudge); allows refreshPositions to show real velocity during position moves
    bool encoders_active_;
    bool guider_active_;

    // In-memory velocity history (status-derived, used by the web UI chart).
    mutable std::mutex velocity_history_mutex_;
    std::condition_variable velocity_history_cv_;
    std::deque<VelocityHistorySample> velocity_history_;
    std::thread velocity_history_thread_;
    std::atomic<bool> velocity_history_running_{false};
    int velocity_history_retention_minutes_{10};
    int velocity_history_sample_interval_ms_{1000};
    uint64_t velocity_history_config_generation_{0};

    // Tracking/guiding CSV telemetry logger.
    logging::TrackingCsvLogger tracking_csv_logger_;
    mutable std::mutex tracking_log_object_mutex_;
    std::string tracking_log_object_key_;
    std::string tracking_log_object_name_;
    bool tpoint_calibrated_;
    bool bootstrap_calibrated_;
    config::BootstrapMode bootstrap_mode_{config::BootstrapMode::BOOTSTRAP_MANUAL};

    // Proxy-owned automatic bootstrap session.  While active, INDI Sync and
    // BOOTSTRAP_CALIBRATION must not inject measurements or run a calibration:
    // the web orchestrator records the operator-confirmed measurement itself.
    // The activity timestamp lets a crashed proxy expire the flag automatically
    // instead of disabling INDI Sync forever.
    std::atomic<bool> auto_bootstrap_active_{false};
    std::atomic<int64_t> auto_bootstrap_last_activity_ms_{0};
    static constexpr int64_t kAutoBootstrapStaleMs = 30 * 60 * 1000;  // 30 minutes

    // Active guide-pulse rate command (signed, servo deg/s) plus the remaining
    // pulse duration.  applyGuiderCorrection() writes them under rate_mutex_ as
    // a velocity pulse at the 0.5x sidereal guide rate; the tracking loop
    // applies the velocity, folds the resulting displacement into
    // guider_pos_offset_axis* (so the recomputed absolute target stays shifted)
    // and clears the rate once the duration expires.
    double guide_rate_axis1_{0.0};
    double guide_rate_axis2_{0.0};
    double guide_remaining_s_axis1_{0.0};
    double guide_remaining_s_axis2_{0.0};
    // Persistent guider position offset (servo degrees), accumulated from the
    // guide-pulse velocity steps and applied to EVERY position /
    // velocity target.  A guide correction must shift the absolute tracking
    // target persistently — a one-shot target shift would be undone by the next
    // recomputed absolute target, moving the drive back and cancelling the pulse.
    double guider_pos_offset_axis1_{0.0};
    double guider_pos_offset_axis2_{0.0};

    // Previous astronomical correction values for delta tracking (E1 fix).
    // Instead of adding the full correction each iteration (which accumulates
    // because current_ra is recomputed from the already-corrected axis1_position_),
    // we track the last applied correction and only add the difference
    // (delta = new_correction - last_correction).
    // Units: servo degrees (axis1) and servo degrees (axis2), matching axis1/2_position_.
    double last_nutation_correction_axis1_{0.0};
    double last_nutation_correction_axis2_{0.0};
    double last_tpoint_correction_axis1_{0.0};
    double last_tpoint_correction_axis2_{0.0};
    double last_refraction_correction_axis1_{0.0};
    double last_refraction_correction_axis2_{0.0};
    double last_pec_correction_axis1_{0.0};
    bool corrections_primed_{false};   // true after the first correction cycle primes the deltas
    bool refraction_masked_{false};    // refraction masked off while below the horizon (hysteresis)
    // Cumulative time-varying astronomical correction (servo degrees) since the
    // tracking session start / last meridian flip.  Folded into the EQUATORIAL
    // position-mode drive target so the incremental corrections reach the motor
    // (§4.1 loop closure) instead of remaining diagnostic-only.
    double accumulated_correction_axis1_{0.0};
    double accumulated_correction_axis2_{0.0};

    // Internal PEC correction provider: telescope axis1 position [deg] → arcsec
    // correction to apply. Installed by main.cpp; null when unused.
    std::function<double(double)> pec_correction_provider_;

    // Soft-limit deceleration-zone rate factor smoothing state.
    double smoothed_rate_factor_{1.0};
    bool rate_factor_primed_{false};

    // Bounded auto-recovery from transient numerical tracking glitches; the
    // retry budget is configured via tracking_config.tracking_error_retries.
    int tracking_error_retry_count_{0};
    // Session-level auto-restart counter (tracking_config.tracking_auto_restart).
    int tracking_auto_restart_count_{0};
    // Self-tuned position-mode lead (seconds).  Initialized from the configured
    // lead on the first position update, then adapted to the observed drive lag.
    double adaptive_lead_s_{0.0};
    
    // Cached last-sent CANopen/HAL motor rates for rate-change detection.
    // The tracking loop sends setVelocity / setVelocityTarget every 100ms
    // iteration; if the rate hasn't changed significantly (>1e-12 deg/s),
    // we skip the CANopen bus write to reduce bus traffic and CPU overhead.
    // Initialized to NaN so the first iteration always triggers a write.
    double last_sent_rate_1_{std::numeric_limits<double>::quiet_NaN()};
    double last_sent_rate_2_{std::numeric_limits<double>::quiet_NaN()};
    
    // ── Velocity-mode drift correction ─────────────────────────────────
    // In velocity mode the drive is steered by a velocity command (an open
    // position loop), so any velocity error integrates into position drift.
    // Every correction interval the controller measures the real drive
    // position against the absolute sky target and applies a proportional,
    // clamped velocity trim:
    //   v_cmd = v_nominal + drift_trim
    //   drift_trim = Kp * (sky_target - actual), |trim| <= DRIFT_MAX_TRIM_DPS
    bool drift_correction_initialized_{false};
    std::chrono::steady_clock::time_point last_drift_correction_time_{};
    double drift_trim_axis1_{0.0};       // [servo deg/s] persistent velocity trim
    double drift_trim_axis2_{0.0};       // [servo deg/s] persistent velocity trim
    
    // Position-mode tracking: iteration counter for periodic position-target
    // updates.  Every N iterations the tracking loop recomputes the celestial
    // target and sends a setPositionTarget to advance the drive.
    size_t last_pos_update_iter_{0};
    // Wall-clock time of the previous position-target update, used to measure
    // the real update interval for the adaptive lead (a slow loop needs a
    // larger lead so the drive never catches up and stalls).
    std::chrono::steady_clock::time_point last_pos_update_time_{};
    double snap_pos_target_axis1_{0.0};
    double snap_pos_target_axis2_{0.0};
    // Dec-target jump diagnostics (tracking loop): remembers the previous
    // axis2 target so a sudden target change (object switch, pier-side
    // re-resolution, TPOINT correction) can be logged with context.
    double prev_dec_target_log_{0.0};
    bool   has_prev_dec_target_log_{false};
    // HA-target jump diagnostics + clamp (Pkt 10/12): remembers the previous
    // axis1 target so a sudden target change (object switch, pier-side
    // re-resolution, near-pole RA singularity) can be logged and clamped.
    double prev_ha_target_log_{0.0};
    bool   has_prev_ha_target_log_{false};
    // Position-rewind bookkeeping (see maybeRewindDriveCounters()).
    std::chrono::steady_clock::time_point last_rewind_check_{};
    std::chrono::steady_clock::time_point last_rewind_fail_log_{};
    // Counter value shifted at the last successful rewind per axis [servo deg];
    // exposed via getStatus() (P2.8) for INDI diagnostics.
    double last_rewind_axis1_{0.0};
    double last_rewind_axis2_{0.0};
    // True once home() has successfully zeroed the drive counters and
    // established home_offset_axis1/2.  Until then the raw drive counter is not
    // a trusted source for the telescope frame (see drivePositionIsTrusted()).
    bool homed_{false};

    // Drive "operation enabled" flicker detection (P1.6).  The STMP42SXI
    // status bit toggles when the drive nears its multi-turn limit or is in a
    // fault state.  Repeated toggling during tracking means the drive is not
    // executing commands — fail fast instead of letting the object escape.
    bool last_drive_enabled_[2]{true, true};
    int drive_enable_flicker_count_[2]{0, 0};

    // Stored celestial target coordinates set by startTracking().
    // The tracking loop uses these to compute the advancing HA target
    // (HA = LST - RA) as sidereal time progresses.  They must NOT be
    // recomputed from axis1_target_ on every iteration because that
    // cancels out the LST advance — the tracking target would stall.
    double tracking_target_ra_hours_{0.0};
    double tracking_target_dec_deg_{0.0};
    
    // Bootstrap calibration computed results
    double bootstrap_ra_correction_arcsec_{0.0};
    double bootstrap_dec_correction_arcsec_{0.0};
    
    // CASUAL bootstrap: estimated orientation quaternion
    config::MountOrientation bootstrap_estimated_orientation_;
    double bootstrap_estimated_quaternion_error_arcsec_{0.0};
    
    // TPOINT calibration computed results
    double tpoint_residual_rms_arcsec_{0.0};
    double tpoint_residual_max_arcsec_{0.0};
    double tpoint_chi_squared_{0.0};
    double tpoint_mean_error_arcsec_{0.0};
    
    // Effective TPoint enabled terms bitmask (from config or DEFAULT_TERMS)
    uint32_t tpoint_enabled_terms_{models::TPointTerms::DEFAULT_TERMS};
    
    // Cached TPoint quality metrics and uncertainties
    std::map<std::string, double> tpoint_quality_metrics_;
    std::vector<double> tpoint_param_uncertainties_;
    Eigen::MatrixXd tpoint_covariance_matrix_;
    
    // Operation counters for metrics
    size_t slew_count_{0};
    size_t track_count_{0};
    size_t calibration_count_{0};
    
    // Tracking loop metrics
    size_t tracking_iteration_count_{0};
    double total_update_time_ms_{0.0};
    
    double tracking_error_ra_;
    double tracking_error_dec_;
    
    std::atomic<bool> tracking_active_{false};
    
    // Re-entrancy guard for notifyStatusChanged(). Prevents deadlock when the
    // status_callback_ itself triggers a state change that calls back into
    // notifyStatusChanged() — the recursive call is safely skipped since the
    // outer call will already have constructed the MountStatus snapshot.
    // Without this guard, the status callback's re-entrant notifyStatusChanged
    // call would block trying to re-acquire state_mutex_ (shared_lock on a
    // shared_mutex already held by the current thread is undefined behavior).
    std::atomic<bool> notify_in_progress_{false};
    
    std::unique_ptr<std::shared_mutex> state_mutex_;
    std::unique_ptr<std::shared_mutex> rate_mutex_;
    std::unique_ptr<std::shared_mutex> env_mutex_;
    
    // Background thread handle for async operations (slew, track, park)
    // Joined on shutdown/destroy to prevent use-after-free
    std::thread work_thread_;

    // ── Deferred-command supervisor (auto-restart, Variant B) ───────────
    // Owns every deferred action so nothing runs on a detached thread with a
    // raw `this`.  Joined in shutdown()/~Impl().
    std::thread supervisor_thread_;
    mutable std::mutex supervisor_mutex_;
    std::condition_variable supervisor_cv_;
    std::condition_variable supervisor_idle_cv_;
    bool supervisor_stop_{false};
    bool supervisor_busy_{false};
    DeferredRestart pending_restart_;
    bool has_pending_restart_{false};
    uint64_t supervisor_generation_{0};

    // ── Split tracking loop: command + telemetry snapshots, io threads ─────
    std::shared_mutex command_mutex_;
    TrackingCommand tracking_command_;
    std::shared_mutex telemetry_mutex_;
    TrackingTelemetry tracking_telemetry_;
    std::thread io_writer_thread_;   // command ticker (high prio, RPDO2)
    std::thread io_reader_thread_;   // telemetry/safety/sensors (normal prio)
    std::atomic<bool> io_active_{false};

    // Protects work_thread_ from concurrent join + assign (data race fix)
    std::unique_ptr<std::shared_mutex> thread_mutex_;

    // Serializes whole startTracking() operations (see the lock at the top of
    // startTracking). Prevents two concurrent tracking sessions from reassigning
    // the still-joinable io/work threads → std::terminate.
    std::recursive_mutex start_tracking_mutex_;

    // ── Gamepad integration ─────────────────────────────────────────
    std::unique_ptr<hal::EvdevGamepadInput> gamepad_input_;
    std::thread gamepad_thread_;
    std::atomic<bool> gamepad_running_{false};
    std::atomic<bool> gamepad_control_enabled_{false};  ///< explicit user consent
    double gamepad_deadzone_{0.15};
    double gamepad_sensitivity_{1.0};
    double gamepad_max_velocity_{5.0};
    bool gamepad_axis0_active_{false};  ///< true when stick was deflected last cycle
    bool gamepad_axis1_active_{false};
    int gamepad_mode_{0};  ///< 0=RAW, 1=CELESTIAL, 2=ALT_AZ, 3=PRECISION
    
    // Speed adjustment via gamepad buttons
    double gamepad_speed_step_{0.5};       ///< Velocity step per speed-up/down button press
    double gamepad_min_velocity_{0.1};     ///< Minimum allowed max velocity
    double gamepad_max_velocity_limit_{20.0}; ///< Maximum allowed max velocity
    
    // Emergency-stop hold-duration tracking (prevents accidental triggers)
    std::chrono::steady_clock::time_point gamepad_es_press_start_{};
    bool gamepad_es_triggered_{false};  ///< true once E-stop fires; reset on release
    
  public:
    void initGamepadInput() {
        if (gamepad_input_) return;
        const auto& gp_cfg = config_.hal_config.gamepad;
        gamepad_deadzone_ = gp_cfg.deadzone > 0.0 ? gp_cfg.deadzone : 0.15;
        gamepad_sensitivity_ = gp_cfg.sensitivity > 0.0 ? gp_cfg.sensitivity : 1.0;
        gamepad_max_velocity_ = gp_cfg.max_velocity_deg_s > 0.0 ? gp_cfg.max_velocity_deg_s : 5.0;
        
        gamepad_mode_ = gp_cfg.gamepad_mode;
        
        gamepad_input_ = std::make_unique<hal::EvdevGamepadInput>();
        std::string dev = gp_cfg.device_path.empty() ? "" : gp_cfg.device_path;
        if (!gamepad_input_->initialize(dev)) {
            MOUNT_LOG_WARN("Gamepad: failed to open device '{}'", dev.empty() ? "(auto)" : dev);
            gamepad_input_.reset();
            return;
        }
        MOUNT_LOG_INFO("Gamepad: connected '{}'", gamepad_input_->getDeviceName());
    }
    
    void startGamepadLoop() {
        if (gamepad_running_) return;
        initGamepadInput();  // ensure device is open (no-op if already)
        if (!gamepad_input_) {
            MOUNT_LOG_WARN("Gamepad: cannot start loop, input not initialised");
            return;
        }
        gamepad_control_enabled_ = true;
        gamepad_running_ = true;
        gamepad_thread_ = std::thread(&Impl::gamepadLoop, this);
    }
    
    void startLx200(MountController& controller) {
        if (!config_.lx200_enabled) return;
        if (lx200_server_ && lx200_server_->isRunning()) return;

        LX200Server::Config cfg;
        cfg.enabled = config_.lx200_enabled;
        cfg.port = config_.lx200_port;
        cfg.baud_rate = config_.lx200_baud_rate;

        lx200_server_ = std::make_unique<LX200Server>(controller, cfg);
        if (!lx200_server_->start()) {
            MOUNT_LOG_WARN("Failed to start LX200 server on {}", cfg.port);
            lx200_server_.reset();
        } else {
            MOUNT_LOG_INFO("LX200 server started on {} @ {} bps", cfg.port, cfg.baud_rate);
        }
    }

    void stopLx200() {
        if (lx200_server_) {
            lx200_server_->stop();
            lx200_server_.reset();
            MOUNT_LOG_INFO("LX200 server stopped");
        }
    }

    bool isLx200Running() const {
        return lx200_server_ && lx200_server_->isRunning();
    }

    std::string getLx200Status() const {
        nlohmann::json j;
        j["enabled"] = config_.lx200_enabled;
        j["running"] = isLx200Running();
        j["port"] = config_.lx200_port;
        j["baud_rate"] = config_.lx200_baud_rate;
        return j.dump();
    }

    void stopGamepad() {
        gamepad_control_enabled_ = false;
        gamepad_running_ = false;
        if (gamepad_thread_.joinable()) {
            gamepad_thread_.join();
        }
        if (gamepad_input_) {
            gamepad_input_->shutdown();
            gamepad_input_.reset();
        }
        MOUNT_LOG_INFO("Gamepad: stopped");
    }
    
    void setGamepadMode(int mode) {
        if (mode < 0 || mode > 3) {
            MOUNT_LOG_WARN("Gamepad: invalid mode {}, ignoring", mode);
            return;
        }
        if (mode == gamepad_mode_) return;
        
        gamepad_mode_ = mode;
        hal_config_.gamepad.gamepad_mode = mode;
        
        const char* mode_names[] = {"RAW", "CELESTIAL", "ALT_AZ", "PRECISION"};
        MOUNT_LOG_INFO("Gamepad: mode set to {}", mode_names[mode]);
    }
    
    void gamepadLoop() {
        MOUNT_LOG_INFO("Gamepad: polling started");
        while (gamepad_running_) {
            if (!gamepad_input_ || !gamepad_input_->isConnected()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            auto state = gamepad_input_->readState();
            if (!state.connected) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            
            // If the user hasn't explicitly enabled manual control
            // via the UI button, do NOT send any CANopen commands.
            // This prevents race conditions with node state transitions
            // during startup.
            if (!gamepad_control_enabled_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            
            // ── Button actions ──────────────────────────────────
            // Emergency stop: require the button to be held for
            // GAMEPAD_ES_HOLD_MS (500 ms) before triggering.
            // This prevents accidental activation from button noise
            // or brief presses during vigorous stick use.
            if (state.button_emergency_stop) {
                auto now_es = std::chrono::steady_clock::now();
                
                if (!gamepad_es_triggered_) {
                    // Button just pressed — record start time
                    if (gamepad_es_press_start_ == std::chrono::steady_clock::time_point{}) {
                        gamepad_es_press_start_ = now_es;
                    }
                    
                    constexpr auto GAMEPAD_ES_HOLD_MS = std::chrono::milliseconds(500);
                    auto held_for = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now_es - gamepad_es_press_start_);
                    
                    if (held_for >= GAMEPAD_ES_HOLD_MS) {
                        MOUNT_LOG_WARN("Gamepad: EMERGENCY STOP (held for {} ms)", held_for.count());
                        publishStop();
                        if (hal_axis1_motor_) hal_axis1_motor_->emergencyStop();
                        if (hal_axis2_motor_) hal_axis2_motor_->emergencyStop();
                        state_ = MountStatus::State::ERROR;
                        error_message_ = "Gamepad emergency stop";
                        gamepad_es_triggered_ = true;
                    }
                }
                // Do NOT break — the loop continues running so that
                // after clearErrors() returns to IDLE, gamepad control
                // resumes without needing to call StartGamepad again.
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            } else {
                // Button released — reset emergency-stop tracking
                gamepad_es_press_start_ = std::chrono::steady_clock::time_point{};
                gamepad_es_triggered_ = false;
            }
            if (state.button_stop) {
                if (hal_axis1_motor_) hal_axis1_motor_->stop();
                if (hal_axis2_motor_) hal_axis2_motor_->stop();
                MOUNT_LOG_INFO("Gamepad: STOP");
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (state.button_park) {
                MOUNT_LOG_INFO("Gamepad: PARK");
                // Trigger park asynchronously
                if (state_ == MountStatus::State::IDLE) {
                    park();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            if (state.button_unpark) {
                MOUNT_LOG_INFO("Gamepad: UNPARK");
                if (state_ == MountStatus::State::PARKED) {
                    unpark();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (state.button_home) {
                MOUNT_LOG_INFO("Gamepad: HOME");
                // Slew to park position as "home" (convert telescope degrees → servo degrees)
                if (state_ == MountStatus::State::IDLE && hal_axis1_motor_ && hal_axis2_motor_) {
                    double ha_g = config_.mount_config.ha_axis_params.gear_ratio;
                    double dec_g = config_.mount_config.dec_axis_params.gear_ratio;
                    // Convert telescope degrees → RAW servo degrees (subtract
                    // home offset so the drive reaches the correct reference).
                    hal_axis1_motor_->setPosition(
                        config_.safety_config.park_position_axis1 * ha_g - home_offset_axis1_,
                        gamepad_max_velocity_, config_.mount_config.slew_acceleration);
                    hal_axis2_motor_->setPosition(
                        config_.safety_config.park_position_axis2 * dec_g - home_offset_axis2_,
                        gamepad_max_velocity_, config_.mount_config.slew_acceleration);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            if (state.button_bootstrap_calibrate) {
                auto now_bs = std::chrono::steady_clock::now();
                // Debounce: trigger immediately on first press, then at most once per 5 seconds
                if (last_bootstrap_ == std::chrono::steady_clock::time_point{} ||
                    std::chrono::duration_cast<std::chrono::seconds>(now_bs - last_bootstrap_).count() >= 5) {
                    MOUNT_LOG_INFO("Gamepad: BOOTSTRAP CALIBRATION");
                    last_bootstrap_ = now_bs;
                    // Run bootstrap calibration asynchronously (non-blocking)
                    if (!bootstrap_calibrated_ && bootstrap_measurements_.size() >= 3) {
                        runBootstrapCalibration();
                        // Auto-save after calibration
                        if (!config_file_path_.empty()) {
                            saveState(config_file_path_);
                        }
                    } else if (bootstrap_measurements_.size() < 3) {
                        MOUNT_LOG_WARN("Gamepad: bootstrap calibration requires at least 3 measurements (have {})",
                                 bootstrap_measurements_.size());
                    } else {
                        MOUNT_LOG_WARN("Gamepad: bootstrap already calibrated — recalibrating");
                        clearBootstrapMeasurements();
                        runBootstrapCalibration();
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (state.button_tpoint_calibrate) {
                auto now_tp = std::chrono::steady_clock::now();
                // Debounce: trigger immediately on first press, then at most once per 5 seconds
                if (last_tpoint_ == std::chrono::steady_clock::time_point{} ||
                    std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_tpoint_).count() >= 5) {
                    MOUNT_LOG_INFO("Gamepad: TPOINT CALIBRATION");
                    last_tpoint_ = now_tp;
                    if (!tpoint_calibrated_ && tpoint_measurements_.size() >= 3) {
                        runTPointCalibration();
                        if (!config_file_path_.empty()) {
                            saveState(config_file_path_);
                        }
                    } else if (tpoint_measurements_.size() < 3) {
                        MOUNT_LOG_WARN("Gamepad: TPOINT calibration requires at least 3 measurements (have {})",
                                 tpoint_measurements_.size());
                    } else {
                        MOUNT_LOG_WARN("Gamepad: TPOINT already calibrated — recalibrating");
                        clearTPointMeasurements();
                        // Measurements need to be re-added before recalibration
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (state.button_meridian_flip) {
                auto now_mf = std::chrono::steady_clock::now();
                // Debounce: trigger immediately on first press, then at most once per 10 seconds
                if (last_flip_ == std::chrono::steady_clock::time_point{} ||
                    std::chrono::duration_cast<std::chrono::seconds>(now_mf - last_flip_).count() >= 10) {
                    MOUNT_LOG_INFO("Gamepad: MERIDIAN FLIP");
                    last_flip_ = now_mf;
                    if (state_ == MountStatus::State::TRACKING &&
                        config_.safety_config.meridian_flip_enabled) {
                        executeMeridianFlip();
                    } else {
                        MOUNT_LOG_WARN("Gamepad: meridian flip rejected — not TRACKING or flip disabled");
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            if (state.button_mode_cycle) {
                auto now_mc = std::chrono::steady_clock::now();
                // Debounce: trigger immediately on first press, then 500ms between changes
                if (last_mode_cycle_ == std::chrono::steady_clock::time_point{} ||
                    std::chrono::duration_cast<std::chrono::milliseconds>(now_mc - last_mode_cycle_).count() >= 500) {
                    // Cycle: RAW(0) → CELESTIAL(1) → ALT_AZ(2) → PRECISION(3) → RAW(0)
                    int new_mode = (gamepad_mode_ + 1) % 4;
                    setGamepadMode(new_mode);
                    last_mode_cycle_ = now_mc;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (state.button_clear_errors) {
                auto now_ce = std::chrono::steady_clock::now();
                // Debounce: trigger immediately on first press, then at most once per 2 seconds
                if (last_clear_ == std::chrono::steady_clock::time_point{} ||
                    std::chrono::duration_cast<std::chrono::seconds>(now_ce - last_clear_).count() >= 2) {
                    MOUNT_LOG_INFO("Gamepad: CLEAR ERRORS");
                    last_clear_ = now_ce;
                    clearErrors();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (state.button_speed_up || state.button_speed_down) {
                auto now_sc = std::chrono::steady_clock::now();
                // Debounce: trigger immediately on first press, then 300ms between changes
                if (last_speed_change_ == std::chrono::steady_clock::time_point{} ||
                    std::chrono::duration_cast<std::chrono::milliseconds>(now_sc - last_speed_change_).count() >= 300) {
                    double step = gamepad_speed_step_;
                    if (state.button_speed_down) step = -step;
                    double new_vel = gamepad_max_velocity_ + step;
                    new_vel = std::clamp(new_vel, gamepad_min_velocity_, gamepad_max_velocity_limit_);
                    if (std::abs(new_vel - gamepad_max_velocity_) > 0.001) {
                        gamepad_max_velocity_ = new_vel;
                        MOUNT_LOG_INFO("Gamepad: max velocity adjusted to {:.1f} deg/s", gamepad_max_velocity_);
                        last_speed_change_ = now_sc;
                    }
                }
                // Don't continue – allow simultaneous axis control
            }
            
            // Skip axis control when in ERROR state (emergency stop active).
            // The loop continues running so that after clearErrors() transitions
            // back to IDLE, gamepad control resumes automatically.
            if (state_ == MountStatus::State::ERROR) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            
            // ── Axis control (left stick → axis 0=HA/RA, axis 1=Dec) ──
            // Only send velocity commands when the stick is actively
            // deflected. When the stick returns to centre we issue a
            // single zero-velocity stop and then go silent so that
            // position-mode slewing / tracking is not disrupted.
            if (hal_axis1_motor_ && hal_axis2_motor_) {
                double dead = gamepad_deadzone_;
                
                auto applyAxis = [&](double raw, double& out) {
                    if (std::abs(raw) < dead) { out = 0.0; return; }
                    // Rescale: (raw - dead*sign) / (1 - dead)
                    double sign = (raw > 0) ? 1.0 : -1.0;
                    out = sign * (std::abs(raw) - dead) / (1.0 - dead);
                    out *= gamepad_sensitivity_;
                };
                
                double vel0 = 0.0, vel1 = 0.0;
                applyAxis(state.axis_lx, vel0);  // Left stick X → axis 0
                applyAxis(state.axis_ly, vel1);  // Left stick Y → axis 1
                
                bool axis0_deflected = (std::abs(vel0) > 0.001);
                bool axis1_deflected = (std::abs(vel1) > 0.001);
                
                if (gamepad_mode_ == 0 || !bootstrap_calibrated_ || !astro_calc_ || (gamepad_mode_ == 3 && !tpoint_calibrated_)) {
                    // ── RAW mode (or fallback when uncalibrated) ──
                    vel0 *= gamepad_max_velocity_;
                    vel1 *= gamepad_max_velocity_;

                    if (hal_axis1_motor_->isEnabled()) {
                        if (axis0_deflected || gamepad_axis0_active_) {
                            hal_axis1_motor_->setVelocity(vel0, config_.mount_config.slew_acceleration);
                        }
                    }
                    gamepad_axis0_active_ = axis0_deflected;
                    
                    if (hal_axis2_motor_->isEnabled()) {
                        if (axis1_deflected || gamepad_axis1_active_) {
                            hal_axis2_motor_->setVelocity(vel1, config_.mount_config.slew_acceleration);
                        }
                    }
                    gamepad_axis1_active_ = axis1_deflected;
                } else if (axis0_deflected || axis1_deflected) {
                    // ── Coordinate-based navigation (CELESTIAL or ALT_AZ) ──
                    const double dt = 0.02;  // ~50 Hz poll rate
                    double jd = core::AstronomicalCalculations::getCurrentJulianDate();

                    // The coordinate transforms below operate in TELESCOPE
                    // degrees, while axis1/2_position_ are SERVO degrees
                    // (telescope × gear ratio).  Convert once here and convert
                    // the telescope delta back to a servo velocity at the end.
                    // Feeding the raw servo positions into the spherical
                    // transforms produced a velocity ~gear_ratio× too large —
                    // the "RA axis accelerates to max speed then stops"
                    // symptom during manual centering.
                    const double ha_gear_gp = haGear();
                    const double dec_gear_gp = decGear();
                    const double axis1_tel = axis1_position_ / ha_gear_gp;
                    const double axis2_tel = axis2_position_ / dec_gear_gp;
                    double new_axis1_tel = axis1_tel;
                    double new_axis2_tel = axis2_tel;

                    if (gamepad_mode_ == 1 || gamepad_mode_ == 3) {
                        // CELESTIAL / PRECISION: LX → dRA/dt, LY → dDec/dt
                        double speed_factor = (gamepad_mode_ == 3) ? 0.1 : 1.0;  // PRECISION = 1/10th speed
                        auto [current_ra, current_dec] = astro_calc_->mountOrientationToEquatorial(
                            axis1_tel, axis2_tel, jd, mount_orientation_.quaternion,
                            config_.mount_config.axis_convention);

                        double dRA = vel0 * gamepad_max_velocity_ * speed_factor * dt / 15.0;
                        double dDec = vel1 * gamepad_max_velocity_ * speed_factor * dt;
                        double new_ra = current_ra + dRA;
                        double new_dec = std::clamp(current_dec + dDec, -90.0, 90.0);

                        auto [m1, m2] = astro_calc_->equatorialToMountOrientation(
                            new_ra, new_dec, jd, mount_orientation_.quaternion,
                            config_.mount_config.axis_convention);
                        new_axis1_tel = m1;
                        new_axis2_tel = m2;
                    } else if (gamepad_mode_ == 2) {
                        // ALT_AZ: LY → dAlt/dt (deg/s), LX → dAz/dt (deg/s)
                        auto [current_ra, current_dec] = astro_calc_->mountOrientationToEquatorial(
                            axis1_tel, axis2_tel, jd, mount_orientation_.quaternion,
                            config_.mount_config.axis_convention);
                        auto [current_alt, current_az] = astro_calc_->equatorialToHorizontal(
                            current_ra, current_dec, jd, false);

                        double dAlt = vel1 * gamepad_max_velocity_ * dt;
                        double dAz = vel0 * gamepad_max_velocity_ * dt;
                        double new_alt = std::clamp(current_alt + dAlt, 0.0, 90.0);
                        double new_az = std::fmod(current_az + dAz + 360.0, 360.0);

                        auto [new_ra, new_dec] = astro_calc_->horizontalToEquatorial(
                            new_alt, new_az, jd, false);
                        auto [m1, m2] = astro_calc_->equatorialToMountOrientation(
                            new_ra, new_dec, jd, mount_orientation_.quaternion,
                            config_.mount_config.axis_convention);
                        new_axis1_tel = m1;
                        new_axis2_tel = m2;
                    }

                    // Telescope-frame delta → servo deg/s.  Wrap the periodic
                    // axis to the shortest path so crossing the 0°/360° boundary
                    // never commands a full extra revolution.
                    double d_axis1_tel = new_axis1_tel - axis1_tel;
                    double d_axis2_tel = new_axis2_tel - axis2_tel;
                    if (config_.mount_config.axis_convention == config::AxisConvention::EQUATORIAL_LIKE) {
                        if (d_axis1_tel > 180.0) d_axis1_tel -= 360.0;
                        else if (d_axis1_tel < -180.0) d_axis1_tel += 360.0;
                    } else {
                        if (d_axis2_tel > 180.0) d_axis2_tel -= 360.0;
                        else if (d_axis2_tel < -180.0) d_axis2_tel += 360.0;
                    }
                    double mount_vel0 = d_axis1_tel * ha_gear_gp / dt;
                    double mount_vel1 = d_axis2_tel * dec_gear_gp / dt;

                    // Clamp to max velocity (reduced for PRECISION mode)
                    double max_vel = (gamepad_mode_ == 3) ? gamepad_max_velocity_ * 0.1 : gamepad_max_velocity_;
                    mount_vel0 = std::clamp(mount_vel0, -max_vel, max_vel);
                    mount_vel1 = std::clamp(mount_vel1, -max_vel, max_vel);
                    
                    if (hal_axis1_motor_->isEnabled()) {
                        hal_axis1_motor_->setVelocity(mount_vel0, config_.mount_config.slew_acceleration);
                    }
                    if (hal_axis2_motor_->isEnabled()) {
                        hal_axis2_motor_->setVelocity(mount_vel1, config_.mount_config.slew_acceleration);
                    }
                    gamepad_axis0_active_ = true;
                    gamepad_axis1_active_ = true;
                } else {
                    // Stick released – stop coordinate-based motion
                    if (gamepad_axis0_active_) {
                        if (hal_axis1_motor_->isEnabled()) {
                            hal_axis1_motor_->setVelocity(0.0, config_.mount_config.slew_acceleration);
                        }
                        gamepad_axis0_active_ = false;
                    }
                    if (gamepad_axis1_active_) {
                        if (hal_axis2_motor_->isEnabled()) {
                            hal_axis2_motor_->setVelocity(0.0, config_.mount_config.slew_acceleration);
                        }
                        gamepad_axis1_active_ = false;
                    }
                }
            }
            
            std::this_thread::sleep_for(std::chrono::milliseconds(20)); // ~50 Hz
        }
        // Stop all motion on exit
        if (hal_axis1_motor_) hal_axis1_motor_->stop();
        if (hal_axis2_motor_) hal_axis2_motor_->stop();
        MOUNT_LOG_INFO("Gamepad: polling stopped");
    }
    
    // Internal version: caller must already hold thread_mutex_ lock
    void joinWorkThreadLocked() {
        // Stop and join the io threads first so they can no longer consume
        // commands or publish telemetry.
        io_active_ = false;
        if (io_writer_thread_.joinable()) {
            io_writer_thread_.join();
        }
        if (io_reader_thread_.joinable()) {
            io_reader_thread_.join();
        }
        if (work_thread_.joinable()) {
            work_thread_.join();
        }
    }
    
    // Public version: acquires thread_mutex_ internally
    void joinWorkThread() {
        std::lock_guard<std::shared_mutex> lock(*thread_mutex_);
        joinWorkThreadLocked();
    }
    
    ControllerConfig config_;
    config::MountOrientation mount_orientation_;
    std::vector<Measurement> bootstrap_measurements_;
    std::vector<Measurement> tpoint_measurements_;
    std::unique_ptr<models::TPointModel> tpoint_model_;
    std::unique_ptr<core::AstronomicalCalculations> astro_calc_;
    std::unique_ptr<models::EphemerisTrackerManager> ephemeris_manager_;
    std::unique_ptr<hal::HALInterface> hal_interface_;
    hal::HALConfig hal_config_;
    std::unique_ptr<PositionKalmanFilter> position_kf_;
    
    // HAL component instances (created from hal_interface_ during initialize())
    std::unique_ptr<hal::MotorControl> hal_axis1_motor_;
    std::unique_ptr<hal::MotorControl> hal_axis2_motor_;
    std::unique_ptr<hal::EncoderReader> hal_axis1_encoder_;
    std::unique_ptr<hal::EncoderReader> hal_axis2_encoder_;
    std::unique_ptr<hal::SafetyMonitor> hal_safety_monitor_;
    std::unique_ptr<hal::SensorInterface> hal_sensor_interface_;
    
    // Encoder type storage
    bool encoder_absolute_;
    
    // Environmental parameters
    double env_temperature_;
    double env_pressure_;
    double env_humidity_;
    
    // Guider connection string
    std::string guider_connection_;
    
    // Field rotation time tracking (non-static, per-instance)
    mutable double last_field_rotation_time_;
    
    // State-transition / error history (see recordStateHistory()).
    mutable std::mutex history_mutex_;
    mutable std::deque<MountController::StateTransition> transition_history_;
    mutable std::deque<MountController::StateError> error_history_;
    mutable MountStatus::State history_last_state_{MountStatus::State::UNINITIALIZED};
    mutable bool history_initialized_{false};
    mutable std::string history_last_error_;
    mutable std::string pending_reason_hint_;
    mutable std::chrono::steady_clock::time_point pending_reason_hint_time_{};

    // Meridian flip tracking
    bool meridian_flip_pending_{false};
    std::chrono::steady_clock::time_point meridian_flip_pending_time_;
    /// P1-5: the armed flip must ignore the configured delay because the cable
    /// headroom does not cover the delay drift plus the deceleration margin.
    bool meridian_flip_immediate_{false};
    /// Throttling for the winding-budget warning.
    std::chrono::steady_clock::time_point last_winding_warning_{};
    /// Throttling for the "meridian flip suppressed" WARN (P0-3).
    std::chrono::steady_clock::time_point last_flip_suppressed_warn_{};
    /// Throttling for the "meridian flip target rejected" WARN emitted by
    /// computeFlipTargets() (which may run on every tracking iteration).
    std::chrono::steady_clock::time_point last_flip_target_reject_warn_{};
    /// Throttling for the "soft limit deceleration active" WARN (P0-4).
    std::chrono::steady_clock::time_point last_decel_warn_{};
    /// Result of the last computeFlipTargets(): false when the commanded target
    /// would be unreachable (outside the axis soft limits or non-finite).
    bool flip_targets_valid_{false};
    bool meridian_flip_in_progress_{false};
    bool meridian_flipped_{false};
    int pier_side_{1};
    double time_to_meridian_{0.0};
    std::chrono::steady_clock::time_point flip_start_time_;
    bool flip_targets_sent_{false};
    std::chrono::steady_clock::time_point flip_target_sent_time_{};
    int flip_soft_limit_cooldown_{0};  // Suppress soft limits for N iterations after flip completes
    double flip_ha_target_{0.0};
    double flip_dec_target_{0.0};
    double flip_original_ra_{0.0};
    double flip_original_dec_{0.0};
    
    // Soft limit tracking state
    double soft_limit_distance_axis1_{0.0};
    double soft_limit_distance_axis2_{0.0};
    bool soft_limit_warning_active_{false};
    bool soft_limit_deceleration_active_{false};
    std::string soft_limit_warning_message_;

    // Per-session diagnostics and debounce state (replaces former static locals
    // so the state is visible, reset between sessions, and instance-local).
    size_t flip_log_counter_{0};
    bool pos_mode_logged_{false};
    size_t diag_log_counter_{0};
    int dec_desync_count_{0};   // consecutive Dec-axis desync detections
    // Drive-stall detection (frozen position feedback while motion is commanded).
    // Timestamp (steady clock, ms) of the last applied guider correction.  The
    // stall detector restarts its observation window whenever this changes —
    // guider pulses deliberately move the target and a calibration pulse train
    // can leave the drive with almost no net displacement over 10 s.
    std::atomic<int64_t> last_guider_correction_ms_{0};
    int64_t last_stall_guide_ms_{0};
    double last_stall_drive1_{0.0};
    double last_stall_drive2_{0.0};
    // Commanded target at the start of the current stall-check window.  Used to
    // arm the detector only for axes whose target actually advanced, so a small
    // Dec correction velocity cannot be mistaken for a frozen drive.
    double last_stall_target1_{0.0};
    double last_stall_target2_{0.0};
    // Commanded target at the previous stall check.  A large jump between two
    // checks is a commanded step (new target, guider pulse, TPOINT correction),
    // so the window is restarted instead of being reported as a stall.
    double last_seen_target1_{0.0};
    double last_seen_target2_{0.0};
    std::chrono::steady_clock::time_point last_stall_check_{};
    bool stall_check_initialized_{false};
    double last_dec_residual_{std::numeric_limits<double>::quiet_NaN()};  // previous Dec target residual for progress detection
    int large_residual_count_{0};  // consecutive updates with a large non-shrinking residual (Pkt 11)
    double last_large_residual_{std::numeric_limits<double>::quiet_NaN()};  // previous peak HA/Dec residual for progress detection
    bool catchup_active_axis1_{false};  // close/far catch-up hysteresis state (RA)
    bool catchup_active_axis2_{false};  // close/far catch-up hysteresis state (Dec)
    int legacy_encoder_read_counter_{0};  // decimation counter for legacy KF reads
    bool vel_mode_logged_{false};
    bool alt_az_pos_mode_logged_{false};
    bool alt_az_vel_mode_logged_{false};
    size_t drift_diag_counter_{0};
    int refresh_log_counter_{0};
    std::chrono::steady_clock::time_point last_bootstrap_{};
    std::chrono::steady_clock::time_point last_tpoint_{};
    std::chrono::steady_clock::time_point last_flip_{};
    std::chrono::steady_clock::time_point last_mode_cycle_{};
    std::chrono::steady_clock::time_point last_clear_{};
    std::chrono::steady_clock::time_point last_speed_change_{};
    
};

MountController::MountController()
    : pimpl(std::make_unique<Impl>()) {}

MountController::MountController(std::unique_ptr<hal::HALInterface> hal_interface)
    : pimpl(std::make_unique<Impl>(std::move(hal_interface))) {}

MountController::~MountController() {
    // Ensure the background work thread is joined before destroying Impl members.
    // Without this, the compiler-generated ~Impl() would destroy hal_interface_
    // before work_thread_, potentially leaving the work thread accessing
    // already-freed memory (segfault) or calling std::terminate() on a
    // joinable std::thread.
    if (pimpl) {
        pimpl->shutdown();
    }
}

bool MountController::initialize(const ControllerConfig& config) {
    return pimpl->initialize(config);
}

void MountController::shutdown() {
    pimpl->shutdown();
}

bool MountController::slewToEquatorial(double ra, double dec) {
    pimpl->noteCommandReason("Slew command (equatorial)");
    return pimpl->slewToEquatorial(ra, dec);
}

bool MountController::slewToHorizontal(double altitude, double azimuth) {
    pimpl->noteCommandReason("Slew command (horizontal)");
    return pimpl->slewToHorizontal(altitude, azimuth);
}

bool MountController::syncToEquatorial(double ra, double dec) {
    pimpl->noteCommandReason("Sync command (equatorial)");
    return pimpl->syncToEquatorial(ra, dec);
}

void MountController::setPecCorrectionProvider(std::function<double(double)> provider) {
    pimpl->setPecCorrectionProvider(std::move(provider));
}

bool MountController::startTracking(double ra, double dec, config::TrackingMode mode,
                                    double customRateRaArcsecPerSec,
                                    double customRateDecArcsecPerSec) {
    pimpl->noteCommandReason("Tracking command");
    return pimpl->startTracking(ra, dec, mode,
                                customRateRaArcsecPerSec, customRateDecArcsecPerSec);
}

void MountController::stop() {
    pimpl->noteCommandReason("Stop command");
    pimpl->stop();
}

void MountController::park() {
    pimpl->noteCommandReason("Park command");
    pimpl->park();
}

void MountController::unpark() {
    pimpl->noteCommandReason("Unpark command");
    pimpl->unpark();
}

void MountController::clearErrors() {
    pimpl->noteCommandReason("Errors cleared by operator");
    pimpl->clearErrors();
}

MountController::MountStatus MountController::getStatus() const {
    return pimpl->getStatus();
}

std::string MountController::getStateReason() const {
    return pimpl->getStateReason();
}

std::vector<MountController::StateTransition>
MountController::getRecentStateTransitions(size_t max_count) const {
    return pimpl->getRecentStateTransitions(max_count);
}

std::vector<MountController::StateError>
MountController::getRecentErrors(size_t max_count) const {
    return pimpl->getRecentErrors(max_count);
}

MountController::VelocityHistoryResult MountController::getVelocityHistory(
    const std::chrono::system_clock::time_point& start,
    const std::chrono::system_clock::time_point& end) const {
    return pimpl->getVelocityHistory(start, end);
}

void MountController::refreshPositions() {
    pimpl->refreshPositionsFromHAL();
}


// Bootstrap calibration methods
bool MountController::addBootstrapMeasurement(double observed_ra, double observed_dec,
                                              double expected_ra, double expected_dec,
                                              double mount_ha, double mount_dec,
                                              bool observed_is_absolute) {
    return pimpl->addBootstrapMeasurement(observed_ra, observed_dec,
                                         expected_ra, expected_dec,
                                         mount_ha, mount_dec,
                                         observed_is_absolute);
}

bool MountController::runBootstrapCalibration() {
    return pimpl->runBootstrapCalibration();
}

void MountController::setAutoBootstrapActive(bool active) {
    pimpl->setAutoBootstrapActive(active);
}

bool MountController::isAutoBootstrapActive() const {
    return pimpl->isAutoBootstrapActive();
}

bool MountController::isBootstrapCalibrated() const {
    return pimpl->isBootstrapCalibrated();
}

void MountController::clearBootstrapMeasurements() {
    pimpl->clearBootstrapMeasurements();
}

size_t MountController::getBootstrapMeasurementCount() const {
    return pimpl->getBootstrapMeasurementCount();
}

double MountController::getBootstrapQuaternionErrorArcsec() const {
    return pimpl->getBootstrapQuaternionErrorArcsec();
}

double MountController::getBootstrapRaCorrectionArcsec() const {
    return pimpl->getBootstrapRaCorrectionArcsec();
}

double MountController::getBootstrapDecCorrectionArcsec() const {
    return pimpl->getBootstrapDecCorrectionArcsec();
}

bool MountController::setBootstrapMode(config::BootstrapMode mode) {
    return pimpl->setBootstrapMode(mode);
}

auto MountController::getBootstrapMode() const -> config::BootstrapMode {
    return pimpl->getBootstrapMode();
}

// Metrics and counters accessors
size_t MountController::getSlewCount() const {
    return pimpl->getSlewCount();
}

size_t MountController::getTrackCount() const {
    return pimpl->getTrackCount();
}

size_t MountController::getCalibrationCount() const {
    return pimpl->getCalibrationCount();
}

size_t MountController::getTrackingIterationCount() const {
    return pimpl->getTrackingIterationCount();
}

double MountController::getTotalUpdateTimeMs() const {
    return pimpl->getTotalUpdateTimeMs();
}

// TPOINT calibration metrics accessors
size_t MountController::getTPointMeasurementCount() const {
    return pimpl->getTPointMeasurementCount();
}

double MountController::getTPointResidualRmsArcsec() const {
    return pimpl->getTPointResidualRmsArcsec();
}

double MountController::getTPointResidualMaxArcsec() const {
    return pimpl->getTPointResidualMaxArcsec();
}

double MountController::getTPointChiSquared() const {
    return pimpl->getTPointChiSquared();
}

// TPOINT calibration methods
bool MountController::addTPointMeasurement(double observed_ra, double observed_dec,
                                           double expected_ra, double expected_dec,
                                           double mount_ha, double mount_dec,
                                           double temperature, double pressure,
                                           double humidity,
                                           double proper_motion_ra, double proper_motion_dec,
                                           double parallax, double epoch) {
    return pimpl->addTPointMeasurement(observed_ra, observed_dec,
                                      expected_ra, expected_dec,
                                      mount_ha, mount_dec,
                                      temperature, pressure, humidity,
                                      proper_motion_ra, proper_motion_dec,
                                      parallax, epoch);
}

void MountController::clearTPointMeasurements() {
    pimpl->clearTPointMeasurements();
}

bool MountController::runTPointCalibration() {
    return pimpl->runTPointCalibration();
}

std::string MountController::getTPointParameters() const {
    return pimpl->getTPointParameters();
}

std::vector<double> MountController::getRotationMatrix() const {
    return pimpl->getRotationMatrix();
}

void MountController::setEncodersEnabled(bool enable) {
    pimpl->setEncodersEnabled(enable);
}

void MountController::setEncoderType(bool absolute) {
    pimpl->setEncoderType(absolute);
}

bool MountController::connectGuider(const std::string& connection_string) {
    return pimpl->connectGuider(connection_string);
}

void MountController::disconnectGuider() {
    pimpl->disconnectGuider();
}

void MountController::applyGuiderCorrection(double ra_correction, double dec_correction) {
    pimpl->applyGuiderCorrection(ra_correction, dec_correction);
}

std::tuple<double, double, double> MountController::determinePolePosition(double duration_hours) {
    return pimpl->determinePolePosition(duration_hours);
}

bool MountController::saveState(const std::string& filename) const {
    return pimpl->saveState(filename);
}

bool MountController::loadState(const std::string& filename) {
    return pimpl->loadState(filename);
}

void MountController::setEnvironmentalParams(double temperature, double pressure, double humidity) {
    pimpl->setEnvironmentalParams(temperature, pressure, humidity);
}

bool MountController::setSiteLocation(double latitude, double longitude, double altitude) {
    return pimpl->setSiteLocation(latitude, longitude, altitude);
}

void MountController::setStatusCallback(std::function<void(const MountStatus&)> callback) {
    // Store in a member variable (we defined it in Impl)
    // This callback would be invoked from status monitoring thread
    pimpl->status_callback_ = callback;
}

void MountController::setErrorCallback(std::function<void(const std::string&)> callback) {
    pimpl->error_callback_ = callback;
}

MountController::ControllerConfig MountController::getConfiguration() const {
    return pimpl->getConfiguration();
}

bool MountController::controlAxis(int axis_id, int mode, double target_position,
                                  double target_velocity, double acceleration, bool relative) {
    return pimpl->controlAxis(axis_id, mode, target_position,
                              target_velocity, acceleration, relative);
}

bool MountController::stopAxis(int axis_id, bool decelerate, double deceleration) {
    return pimpl->stopAxis(axis_id, decelerate, deceleration);
}

bool MountController::emergencyStop(int axis_id, bool reset_after) {
    return pimpl->emergencyStop(axis_id, reset_after);
}

bool MountController::getAxisStatus(::astro_mount::AxisStatus& status) const {
    return pimpl->getAxisStatus(status);
}

bool MountController::enableAxis(int axis_id) {
    return pimpl->enableAxis(axis_id);
}

double MountController::getAxisVelocity(int axis_id) const {
    return pimpl->getAxisVelocity(axis_id);
}

bool MountController::setAxisPid(int axis_id, int loop, double kp, double ki, double kd) {
    return pimpl->setAxisPid(axis_id, loop, kp, ki, kd);
}

bool MountController::updateConfiguration(const ControllerConfig& config) {
    return pimpl->updateConfiguration(config);
}

void MountController::setConfigFilePath(const std::string& path) {
    pimpl->config_file_path_ = path;
    // Derive the Home-state sidecar path next to the config file so the
    // persisted reference frame survives a controller restart.
    pimpl->home_state_path_ = path.empty() ? std::string{} : path + ".state.json";
}

bool MountController::setMountOrientation(const config::MountOrientation& orientation) {
    return pimpl->setMountOrientation(orientation);
}

auto MountController::getMountOrientation() const -> config::MountOrientation {
    return pimpl->getMountOrientation();
}

bool MountController::uploadEphemeris(const std::string& object_id,
                                     const std::string& object_name,
                                     const std::string& object_type,
                                     const std::vector<std::tuple<std::chrono::system_clock::time_point,
                                                                   double, double, double, double>>& points,
                                     int interpolation_order) {
    return pimpl->uploadEphemeris(object_id, object_name, object_type, points, interpolation_order);
}

std::string MountController::startEphemerisTracking(
    const std::string& object_id,
    const std::chrono::system_clock::time_point& start_time,
    double lead_time_seconds,
    bool wait_at_start,
    bool enable_prediction,
    double prediction_interval_hours,
    const std::string& tracking_mode,
    double custom_rate_ra,
    double custom_rate_dec) {
    return pimpl->startEphemerisTracking(object_id, start_time, lead_time_seconds,
                                        wait_at_start, enable_prediction,
                                        prediction_interval_hours, tracking_mode,
                                        custom_rate_ra, custom_rate_dec);
}

std::string MountController::startEphemerisTrackingWithData(
    const std::string& object_id,
    const std::string& object_name,
    const std::string& object_type,
    const std::vector<std::tuple<std::chrono::system_clock::time_point,
                                  double, double, double, double>>& points,
    const std::chrono::system_clock::time_point& start_time,
    double lead_time_seconds,
    int interpolation_order,
    const std::string& tracking_mode) {
    return pimpl->startEphemerisTrackingWithData(object_id, object_name, object_type,
                                                points, start_time, lead_time_seconds,
                                                interpolation_order, tracking_mode);
}

bool MountController::stopEphemerisTracking(const std::string& tracker_id) {
    return pimpl->stopEphemerisTracking(tracker_id);
}

::astro_mount::EphemerisTrackStatus MountController::getEphemerisTrackStatus(
    const std::string& tracker_id) const {
    return pimpl->getEphemerisTrackStatus(tracker_id);
}

std::vector<std::string> MountController::getActiveEphemerisTrackers() const {
    return pimpl->getActiveEphemerisTrackers();
}

void MountController::clearEphemerisCache() {
    pimpl->clearEphemerisCache();
}

::astro_mount::EphemerisMetrics MountController::getEphemerisMetrics() const {
    return pimpl->getEphemerisMetrics();
}

bool MountController::home(const ::astro_mount::MountHomingRequest& request) {
    pimpl->noteCommandReason("Home command");
    bool result = pimpl->home(request);
    if (result) {
        pimpl->notifyStatusChanged();
    }
    return result;
}

// ============================================
// MERIDIAN FLIP API
// ============================================

bool MountController::executeMeridianFlip() {
    pimpl->noteCommandReason("Manual meridian flip command");
    return pimpl->executeMeridianFlip();
}

bool MountController::unwindHa() {
    pimpl->noteCommandReason("Unwind HA command");
    return pimpl->unwindHa();
}

bool MountController::isMeridianFlipPending() const {
    return pimpl->isMeridianFlipPending();
}

double MountController::getTimeToMeridian() const {
    return pimpl->getTimeToMeridian();
}

int MountController::getPierSide() const {
    return pimpl->getPierSide();
}

// ============================================
// HAL CONFIGURATION API
// ============================================

bool MountController::getHALConfig(::astro_mount::HALConfig& config) const {
    return pimpl->getHALConfig(config);
}

bool MountController::setHALConfig(const ::astro_mount::HALConfigRequest& request) {
    return pimpl->setHALConfig(request);
}

bool MountController::getHALStatus(::astro_mount::HALStatus& status) const {
    return pimpl->getHALStatus(status);
}

bool MountController::reinitializeHAL(const ::astro_mount::HALReinitRequest& request) {
    return pimpl->reinitializeHAL(request);
}

void MountController::startGamepadLoop() {
    pimpl->startGamepadLoop();
}

void MountController::stopGamepad() {
    pimpl->stopGamepad();
}

void MountController::setGamepadMode(GamepadMode mode) {
    pimpl->setGamepadMode(static_cast<int>(mode));
}

// ============================================
// LX200 SERIAL INTERFACE
// ============================================

bool MountController::startLx200() {
    pimpl->startLx200(*this);
    return pimpl->isLx200Running();
}

void MountController::stopLx200() {
    pimpl->stopLx200();
}

bool MountController::isLx200Running() const {
    return pimpl->isLx200Running();
}

std::string MountController::getLx200Status() const {
    return pimpl->getLx200Status();
}

bool MountController::restart() {
    return pimpl->restart();
}

bool MountController::hardRestart() {
    return pimpl->hardRestart();
}

::astro_mount::FieldRotationParams MountController::getFieldRotationParams() const {
    return pimpl->getFieldRotationParams();
}

} // namespace controllers
} // namespace astro_mount

