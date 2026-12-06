#include "core/astronomical_calculations.h"
#include "core/sidereal_time.h"
#include <sofa.h>
#include <sofam.h>
#include <cmath>
#include <iostream>
#include <chrono>
#include <mutex>

// Constants for conversions
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifndef D2R
#define D2R (M_PI / 180.0)  // Degrees to radians
#endif

#ifndef R2D
#define R2D (180.0 / M_PI)  // Radians to degrees
#endif

namespace astro_mount {
namespace core {

class AstronomicalCalculations::Impl {
public:
    Impl() : latitude(0.0), longitude(0.0), altitude(0.0),
             temperature(15.0), pressure(1013.25), humidity(0.5) {}
    
    std::mutex env_mutex_;  // Protects all environmental and location params
    
    double latitude;      // Degrees
    double longitude;     // Degrees
    double altitude;      // Meters
    
    double temperature;   // Celsius
    double pressure;      // hPa
    double humidity;      // 0-1
    
    // SOFA-specific state
    // (would include any SOFA-specific context here)
};

AstronomicalCalculations::AstronomicalCalculations() 
    : pimpl(std::make_unique<Impl>()) {}

AstronomicalCalculations::~AstronomicalCalculations() = default;

void AstronomicalCalculations::setObserverLocation(double latitude, double longitude, double altitude) {
    std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
    pimpl->latitude = latitude;
    pimpl->longitude = longitude;
    pimpl->altitude = altitude;
}

void AstronomicalCalculations::setEnvironmentalParams(double temperature, double pressure, double humidity) {
    std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
    pimpl->temperature = temperature;
    pimpl->pressure = pressure;
    pimpl->humidity = humidity;
}

double AstronomicalCalculations::jdToMjd(double jd) {
    return jd - 2400000.5;
}

double AstronomicalCalculations::getCurrentJulianDate() {
    auto now = std::chrono::system_clock::now();
    auto duration = now.time_since_epoch();
    auto days = std::chrono::duration_cast<std::chrono::duration<double, std::ratio<86400>>>(duration);
    
    // Unix epoch (1970-01-01) is JD 2440587.5
    return 2440587.5 + days.count();
}

std::pair<double, double> AstronomicalCalculations::applyPrecession(double ra, double dec, 
                                                                    double fromEpoch, double toEpoch) {
    // Convert RA/Dec to radians
    double ra_rad = ra * 15.0 * D2R;  // hours to degrees to radians
    double dec_rad = dec * D2R;
    
    // Split epochs using J2000 method for best precision
    // J2000.0 epoch = 2451545.0
    const double J2000 = 2451545.0;
    double fromDate1 = J2000;
    double fromDate2 = fromEpoch - J2000;
    double toDate1 = J2000;
    double toDate2 = toEpoch - J2000;
    
    // Compute precession matrix from J2000 to fromEpoch
    // Using IAU 2006 precession model (iauPmat06) for sub-arcsecond accuracy.
    // IAU 1976 (iauPmat76) drifts by ~0.3 arcsec after 50 years.
    double rFrom[3][3];
    iauPmat06(fromDate1, fromDate2, rFrom);
    
    // Compute precession matrix from J2000 to toEpoch
    double rTo[3][3];
    iauPmat06(toDate1, toDate2, rTo);
    
    // Transpose rFrom to get matrix from fromEpoch to J2000
    double rFromT[3][3];
    iauTr(rFrom, rFromT);
    
    // Combine: r = rTo * rFromT (fromEpoch -> J2000 -> toEpoch)
    double r[3][3];
    iauRxr(rTo, rFromT, r);
    
    // Convert spherical to Cartesian
    double pos[3];
    iauS2c(ra_rad, dec_rad, pos);
    
    // Apply precession
    double pos1[3];
    iauRxp(r, pos, pos1);
    
    // Convert back to spherical
    double ra1, dec1;
    iauC2s(pos1, &ra1, &dec1);
    
    // Normalize RA
    ra1 = iauAnp(ra1);
    
    // Convert back to hours/degrees
    return {ra1 * R2D / 15.0, dec1 * R2D};
}

std::pair<double, double> AstronomicalCalculations::applyNutation(double ra, double dec, double jd) {
    // Convert RA/Dec to radians
    double ra_rad = ra * 15.0 * D2R;
    double dec_rad = dec * D2R;
    
    // Nutation/precession models require TT, not UTC.  The 69 s offset is
    // negligible for the slowly varying nutation angles but converting here
    // keeps the whole pipeline on one explicit time-scale policy.
    const double jd_tt = astro_mount::core::utcToTtJd(jd);

    // Get nutation parameters using IAU 2006 model (iauNut06a).
    // IAU 2000A nutation with adjustments for IAU 2006 precession.
    // Replaces iauNut80() which uses IAU 1980 nutation theory.
    double dpsi, deps;
    iauNut06a(jd_tt, 0.0, &dpsi, &deps);
    
    // Get mean obliquity using IAU 2006 precession model.
    // Replaces iauObl80() which uses IAU 1980 obliquity.
    double epsa = iauObl06(jd_tt, 0.0);
    
    // Create nutation matrix
    double r[3][3];
    iauNumat(epsa, dpsi, deps, r);
    
    // Convert spherical to Cartesian
    double pos[3];
    iauS2c(ra_rad, dec_rad, pos);
    
    // Apply nutation
    double pos1[3];
    iauRxp(r, pos, pos1);
    
    // Convert back to spherical
    double ra1, dec1;
    iauC2s(pos1, &ra1, &dec1);
    
    // Normalize RA
    ra1 = iauAnp(ra1);
    
    // Convert back to hours/degrees
    return {ra1 * R2D / 15.0, dec1 * R2D};
}

double AstronomicalCalculations::applyAtmosphericRefraction(double altitude, double azimuth, double jd) {
    // Convert to radians
    double alt_rad = altitude * D2R;
    double az_rad = azimuth * D2R;
    
    // Simple refraction model (Saemundsson formula)
    // More sophisticated models would use SOFA's refco function
    
    double pressure_mbar, temperature_c;
    {
        std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
        pressure_mbar = pimpl->pressure;
        temperature_c = pimpl->temperature;
    }
    
    // Guard against non-finite altitude (NaN/Inf would propagate through tan()).
    if (!std::isfinite(altitude)) {
        return 0.0;
    }
    
    // Temperature in Kelvin. The Saemundsson formula returns refraction at
    // standard conditions (1010 mbar, 283.15 K = 10 °C); the correction to
    // actual conditions is (P/1010)·(283.15/T), applied exactly ONCE.
    //
    // NUMERICAL CORRECTNESS FIX: the previous code computed
    //   p_corr = P * 283.15 / (T * 1.33322)   and then
    //   r *= p_corr / 1010.0 * 283.15 / T
    // which squared the temperature correction (T² in the denominator) and
    // introduced a spurious mmHg conversion factor (1.33322 = 1013.25/760),
    // systematically underestimating refraction by ~25% at standard conditions.
    const double T_STD = 283.15;  // 10 °C in Kelvin
    const double P_STD = 1010.0;  // standard pressure (mbar) for Saemundsson
    double t_k = temperature_c + 273.15;
    if (t_k <= 0.0) t_k = T_STD;  // guard against non-physical temperature
    double p_t_corr = (pressure_mbar / P_STD) * (T_STD / t_k);
    
    // Clamp altitude to avoid tan singularity near zenith.
    // The Saemundsson formula's argument (h + 10.3/(h + 5.11)) passes through
    // 90° at ~89.89° altitude, where tan(90°) is mathematically undefined.
    // Beyond this point, tan() becomes negative, yielding unphysical negative
    // refraction. Refraction at zenith is zero, so clamping is physically correct.
    // The threshold of 85.0° keeps the tan argument safely below 90° while still
    // capturing meaningful refraction at high altitudes (~5 arcseconds at 85°).
    const double MAX_ALT_FOR_REFRACTION = 85.0;

    // NUMERICAL STABILITY FIX: below the horizon refraction is physically
    // meaningless (the object is not visible) and the Saemundsson argument
    // 10.3/(alt + 5.11) has a pole at alt = -5.11° that produces inf → tan(inf)
    // → NaN. Clamp from below so the pole is never reached.
    if (altitude < -1.0) {
        return 0.0;
    }

    double alt_clamped = std::min(altitude, MAX_ALT_FOR_REFRACTION);

    // Guard the pole denominator with an epsilon so a value extremely close to
    // -5.11° cannot produce a huge (or inf) argument via floating-point round-off.
    double denom = alt_clamped + 5.11;
    if (std::abs(denom) < 1e-9) {
        denom = std::copysign(1e-9, denom);
    }

    // Saemundsson formula (arcminutes at 1010 mbar / 10 °C)
    double r = 1.02 / tan((alt_clamped + 10.3 / denom) * D2R);

    // Guard against negative refraction from tan() when argument exceeds 90°
    // (can still occur with float imprecision near the clamp boundary) and
    // against NaN/Inf (e.g. from the pole above).
    if (!std::isfinite(r) || r < 0.0) r = 0.0;

    // Apply pressure/temperature scaling exactly once.
    r *= p_t_corr;

    return r / 60.0;  // Convert arcminutes to degrees
}

std::pair<double, double> AstronomicalCalculations::equatorialToHorizontal(double ra, double dec, double jd,
                                                                           bool apply_refraction) {
    // Convert RA/Dec to radians
    double ra_rad = ra * 15.0 * D2R;
    double dec_rad = dec * D2R;
    
    // Read location params under lock
    double lat, lon;
    {
        std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
        lat = pimpl->latitude;
        lon = pimpl->longitude;
    }
    
    // Local Apparent Sidereal Time (GAST + longitude), both in radians.
    // GAST (not the linear GMST) is required for consistency with the HA
    // control path; using mean sidereal time or UTC-as-UT1 biases the
    // transform by up to ~16 arcsec (equation of the equinoxes) / ~13.5 arcsec
    // (DUT1).  calculateGAST() converts UTC -> UT1/TT with the configured DUT1.
    double lst = astro_mount::core::calculateGAST(jd) * 15.0 * D2R + lon * D2R;
    
    // Convert to hour angle
    double ha = lst - ra_rad;
    
    // Convert to horizontal coordinates
    double az, alt;
    iauHd2ae(ha, dec_rad, lat * D2R, &az, &alt);
    
    // Apply atmospheric refraction if requested
    if (apply_refraction) {
        double refraction = applyAtmosphericRefraction(alt * R2D, az * R2D, jd);
        alt += refraction * D2R;
    }
    
    // Normalize azimuth
    az = iauAnp(az);
    
    return {alt * R2D, az * R2D};
}

std::pair<double, double> AstronomicalCalculations::horizontalToEquatorial(double altitude, double azimuth, double jd,
                                                                           bool apply_refraction) {
    // Convert to radians
    double alt_rad = altitude * D2R;
    double az_rad = azimuth * D2R;
    
    // Remove atmospheric refraction if requested
    if (apply_refraction) {
        double refraction = applyAtmosphericRefraction(altitude, azimuth, jd);
        alt_rad -= refraction * D2R;
    }
    
    // Read location params under lock
    double lat, lon;
    {
        std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
        lat = pimpl->latitude;
        lon = pimpl->longitude;
    }
    
    // Convert to equatorial coordinates
    double ha, dec;
    iauAe2hd(az_rad, alt_rad, lat * D2R, &ha, &dec);
    
    // Local Apparent Sidereal Time (GAST + longitude), both in radians.
    // Same time-scale policy as equatorialToHorizontal(): UTC -> UT1/TT with
    // the configured DUT1, and apparent (not mean) sidereal time.
    double lst = astro_mount::core::calculateGAST(jd) * 15.0 * D2R + lon * D2R;
    
    // Convert hour angle to right ascension
    double ra = lst - ha;
    
    // Normalize RA
    ra = iauAnp(ra);
    
    return {ra * R2D / 15.0, dec * R2D};
}

std::pair<double, double> AstronomicalCalculations::calculateApparentPlace(double ra, double dec, double jd) {
    // Convert J2000/ICRS RA/Dec to radians
    double ra_rad = ra * 15.0 * D2R;  // hours → degrees → radians
    double dec_rad = dec * D2R;
    
    // Convert spherical to Cartesian (unit vector toward source)
    double pos[3];
    iauS2c(ra_rad, dec_rad, pos);
    
    // Precession/nutation/ephemerides are functions of TT.  Convert the UTC
    // Julian Date once and use it for every SOFA call below.
    const double jd_tt = astro_mount::core::utcToTtJd(jd);

    // Step 1: Precess from J2000 (JD DJ00 = 2451545.0) to target date
    // Using IAU 2006 precession model (iauPmat06) for consistency with applyPrecession().
    // Previously used iauPmat76 (IAU 1976) — difference of ~0.3 arcsec after 50 years.
    double rprec[3][3];
    iauPmat06(DJ00, jd_tt - DJ00, rprec);
    
    double pos_prec[3];
    iauRxp(rprec, pos, pos_prec);
    
    // Step 2: Apply nutation using IAU 2006 model
    // iauNut06a provides IAU 2000A nutation adjusted for IAU 2006 precession,
    // replacing iauNut80 (IAU 1980) which differs by up to ~0.3 arcsec.
    double dpsi, deps;
    iauNut06a(jd_tt, 0.0, &dpsi, &deps);
    // Mean obliquity from IAU 2006 model, replacing iauObl80 (IAU 1980).
    double epsa = iauObl06(jd_tt, 0.0);
    
    double rnut[3][3];
    iauNumat(epsa, dpsi, deps, rnut);
    
    double pos_nut[3];
    iauRxp(rnut, pos_prec, pos_nut);
    
    // Step 3: Apply annual aberration
    double pvh[2][3], pvb[2][3];
    int epv_status = iauEpv00(jd_tt, 0.0, pvh, pvb);
    
    // Convert barycentric velocity from AU/day to units of c
    const double C_AUDAY = 173.1446326846693;
    double v_vec[3];
    for (int i = 0; i < 3; i++) {
        v_vec[i] = pvb[1][i] / C_AUDAY;
    }
    
    // Compute Earth-Sun distance (AU) from Earth's heliocentric position
    double sun_dist = std::sqrt(pvh[0][0] * pvh[0][0] +
                                pvh[0][1] * pvh[0][1] +
                                pvh[0][2] * pvh[0][2]);
    
    // Compute bm1 = sqrt(1 - |v|^2), the reciprocal Lorentz factor
    double v2 = v_vec[0]*v_vec[0] + v_vec[1]*v_vec[1] + v_vec[2]*v_vec[2];
    double bm1 = std::sqrt(1.0 - v2);
    
    double pos_aber[3];
    iauAb(pos_nut, v_vec, sun_dist, bm1, pos_aber);
    
    double ra1, dec1;
    iauC2s(pos_aber, &ra1, &dec1);
    ra1 = iauAnp(ra1);
    
    return {ra1 * R2D / 15.0, dec1 * R2D};
}

double AstronomicalCalculations::calculateFieldRotation(double ra, double dec, double jd,
                                                       const std::vector<double>& mountOrientation) {
    // NaN guard on inputs
    if (!std::isfinite(ra) || !std::isfinite(dec) || !std::isfinite(jd)) {
        return 0.0;
    }
    
    // Convert target to horizontal coordinates to check visibility
    auto [alt, az] = equatorialToHorizontal(ra, dec, jd, true);
    
    // If target is at or below the horizon, field rotation is not meaningful
    // Also guard against NaN/Inf altitude (propagation from upstream calculation)
    if (!std::isfinite(alt) || alt <= 0.0) {
        return 0.0;
    }
    
    // Clamp altitude away from horizon to prevent sin(alt) → 0 singularity
    // in the parallactic angle calculation. At alt < 1°, field rotation
    // diverges and atmospheric dispersion dominates anyway.
    if (alt < 1.0) {
        alt = 1.0;
    }
    
    // Step 1: Compute the parallactic angle at the target position
    // The parallactic angle is the angle between the direction of the celestial pole
    // and the zenith direction at the target. For an alt-az mount, this IS the
    // field rotation angle.
    
    // Get observer latitude from pimpl
    double lat;
    {
        std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
        lat = pimpl->latitude;
    }
    
    // Guard against non-finite latitude (e.g., uninitialized pimpl)
    if (!std::isfinite(lat)) {
        return 0.0;
    }
    
    double q = calculateParallacticAngle(ra, dec, jd, lat);
    
    // Guard against NaN from parallactic angle calculation
    if (!std::isfinite(q)) {
        return 0.0;
    }
    
    // Step 2: If mount orientation quaternion is provided, adjust field rotation
    // The quaternion represents the mount's orientation relative to the local
    // horizontal frame. We extract the rotation around the vertical (zenith) axis
    // and add it to the parallactic angle to get the effective field rotation
    // for a randomly oriented mount.
    if (mountOrientation.size() >= 4) {
        double qx = mountOrientation[0];
        double qy = mountOrientation[1];
        double qz = mountOrientation[2];
        double qw = mountOrientation[3];
        
        // NaN guard on quaternion components
        if (!std::isfinite(qx) || !std::isfinite(qy) ||
            !std::isfinite(qz) || !std::isfinite(qw)) {
            return q;  // return unadjusted parallactic angle
        }
        
        // Normalize the quaternion
        double norm = std::sqrt(qx*qx + qy*qy + qz*qz + qw*qw);
        if (norm > 1.0e-12) {
            qx /= norm; qy /= norm; qz /= norm; qw /= norm;
        } else {
            return q;  // zero quaternion, return unadjusted angle
        }
        
        // Extract the yaw angle (rotation around vertical/zenith axis) from quaternion.
        // For a quaternion representing rotation from horizontal frame to mount frame:
        // yaw = atan2(2*(w*z + x*y), 1 - 2*(y^2 + z^2))
        double sin_yaw = 2.0 * (qw * qz + qx * qy);
        double cos_yaw = 1.0 - 2.0 * (qy * qy + qz * qz);
        double mount_yaw_deg = std::atan2(sin_yaw, cos_yaw) * R2D;
        
        // The mount's yaw offset modifies the effective field rotation angle
        q += mount_yaw_deg;
    }
    
    // Normalize to [-180, 180] degrees
    q = std::fmod(q, 360.0);
    if (q > 180.0) q -= 360.0;
    if (q < -180.0) q += 360.0;
    
    return q;
}

// ---------------------------------------------------------------------------
// CASUAL mount coordinate transforms
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Apply quaternion rotation to a 3D vector
 *
 * v' = q * v * q^-1, where q = [qx, qy, qz, qw] with qw the scalar part.
 *
 * @param v Input 3D vector [x, y, z]
 * @param q Quaternion [qx, qy, qz, qw]
 * @return Rotated 3D vector
 */
std::array<double, 3> rotateVectorByQuaternion(const std::array<double, 3>& v,
                                                const std::array<double, 4>& q) {
    double qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    double vx = v[0], vy = v[1], vz = v[2];
    
    // v' = v + 2*qw*(q × v) + 2*(q × (q × v))
    // q × v
    double cross1_x = qy * vz - qz * vy;
    double cross1_y = qz * vx - qx * vz;
    double cross1_z = qx * vy - qy * vx;
    
    // q × (q × v)
    double cross2_x = qy * cross1_z - qz * cross1_y;
    double cross2_y = qz * cross1_x - qx * cross1_z;
    double cross2_z = qx * cross1_y - qy * cross1_x;
    
    return {{
        vx + 2.0 * qw * cross1_x + 2.0 * cross2_x,
        vy + 2.0 * qw * cross1_y + 2.0 * cross2_y,
        vz + 2.0 * qw * cross1_z + 2.0 * cross2_z
    }};
}

} // anonymous namespace

std::pair<double, double> AstronomicalCalculations::mountOrientationToHorizontal(
    double mount_altitude, double mount_azimuth,
    const std::array<double, 4>& mountOrientation,
    config::AxisConvention convention) {
    
    // Normalize quaternion before use.
    double norm = std::sqrt(mountOrientation[0] * mountOrientation[0] +
                            mountOrientation[1] * mountOrientation[1] +
                            mountOrientation[2] * mountOrientation[2] +
                            mountOrientation[3] * mountOrientation[3]);
    if (norm < 1e-12) {
        return {0.0, 0.0};
    }
    double inv_norm = 1.0 / norm;
    double qx = mountOrientation[0] * inv_norm;
    double qy = mountOrientation[1] * inv_norm;
    double qz = mountOrientation[2] * inv_norm;
    double qw = mountOrientation[3] * inv_norm;
    
    // Build the mount-frame unit vector from (axis1, axis2).
    //   ALT_AZ_LIKE:    θ1 = axis1 (altitude-like), θ2 = axis2 (azimuth-like)
    //   EQUATORIAL_LIKE: θ1 = axis2 (Dec-like), θ2 = axis1 (HA-like)
    double theta1_rad, theta2_rad;
    if (convention == config::AxisConvention::EQUATORIAL_LIKE) {
        theta1_rad = mount_azimuth * D2R;   // Dec-like from axis2
        theta2_rad = mount_altitude * D2R;  // HA-like from axis1
    } else {
        theta1_rad = mount_altitude * D2R;  // altitude-like from axis1
        theta2_rad = mount_azimuth * D2R;   // azimuth-like from axis2
    }
    
    std::array<double, 3> mount_vec = {{
        std::cos(theta1_rad) * std::cos(theta2_rad),
        std::cos(theta1_rad) * std::sin(theta2_rad),
        std::sin(theta1_rad)
    }};
    
    // Apply inverse quaternion rotation to get true horizontal vector.
    std::array<double, 4> inv_q = {{ -qx, -qy, -qz, qw }};
    std::array<double, 3> horiz_vec = rotateVectorByQuaternion(mount_vec, inv_q);
    
    // Convert Cartesian vector back to alt/az.
    double horiz_alt = std::asin(horiz_vec[2]) * R2D;
    double horiz_az = std::atan2(horiz_vec[1], horiz_vec[0]) * R2D;
    if (horiz_az < 0.0) horiz_az += 360.0;
    if (horiz_az >= 360.0) horiz_az -= 360.0;
    
    return {horiz_alt, horiz_az};
}

std::pair<double, double> AstronomicalCalculations::mountOrientationToEquatorial(
    double mount_altitude, double mount_azimuth,
    double jd, const std::array<double, 4>& mountOrientation,
    config::AxisConvention convention) {
    
    // Step 1: Convert mount-frame → apparent horizontal via inverse quaternion
    auto [horiz_alt, horiz_az] = mountOrientationToHorizontal(
        mount_altitude, mount_azimuth, mountOrientation, convention);
    
    // Step 2: Convert apparent horizontal to equatorial, removing atmospheric
    // refraction to recover the catalog position. Symmetric with
    // equatorialToMountOrientation(), which applies refraction on the way in.
    return horizontalToEquatorial(horiz_alt, horiz_az, jd, true);
}

std::pair<double, double> AstronomicalCalculations::equatorialToMountOrientation(
    double ra, double dec,
    double jd, const std::array<double, 4>& mountOrientation,
    config::AxisConvention convention) {
    
    // Step 0: Normalize quaternion before use.
    // A non-unit quaternion causes direction error and non-uniform scaling.
    double norm = std::sqrt(mountOrientation[0] * mountOrientation[0] +
                            mountOrientation[1] * mountOrientation[1] +
                            mountOrientation[2] * mountOrientation[2] +
                            mountOrientation[3] * mountOrientation[3]);
    if (norm < 1e-12) {
        // Degenerate quaternion — return invalid coordinates
        return {0.0, 0.0};
    }
    double inv_norm = 1.0 / norm;
    std::array<double, 4> norm_q = {{
        mountOrientation[0] * inv_norm,
        mountOrientation[1] * inv_norm,
        mountOrientation[2] * inv_norm,
        mountOrientation[3] * inv_norm
    }};
    
    // Step 1: Convert celestial RA/Dec to APPARENT (refracted) horizontal
    // coordinates. Refraction is applied to match runBootstrapCalibration(),
    // which fits the orientation quaternion against the apparent (visually
    // centered) star position. mountOrientationToEquatorial() removes it
    // symmetrically so the round-trip recovers the catalog RA/Dec.
    auto [app_alt, app_az] = equatorialToHorizontal(ra, dec, jd, true);
    
    // Step 2: Convert apparent horizontal alt/az to Cartesian unit vector
    double alt_rad = app_alt * D2R;
    double az_rad = app_az * D2R;
    
    std::array<double, 3> horiz_vec = {{
        std::cos(alt_rad) * std::cos(az_rad),     // north
        std::cos(alt_rad) * std::sin(az_rad),     // east
        std::sin(alt_rad)                          // zenith
    }};
    
    // Step 3: Apply quaternion rotation to get mount-frame vector
    std::array<double, 3> mount_vec = rotateVectorByQuaternion(horiz_vec, norm_q);
    
    // Step 4: Convert back to spherical angles in the mount frame.
    double theta1 = std::asin(mount_vec[2]) * R2D;          // latitude-like
    double theta2 = std::atan2(mount_vec[1], mount_vec[0]) * R2D;  // longitude-like
    if (theta2 < 0.0) theta2 += 360.0;
    if (theta2 >= 360.0) theta2 -= 360.0;
    
    if (convention == config::AxisConvention::EQUATORIAL_LIKE) {
        // axis1 = HA-like (θ2), axis2 = Dec-like (θ1)
        return {theta2, theta1};
    }
    // axis1 = altitude-like (θ1), axis2 = azimuth-like (θ2)
    return {theta1, theta2};
}

double AstronomicalCalculations::calculateEarthRotationAngle(double jd) {
    // ERA is a function of UT1, not UTC.  Convert with the configured DUT1;
    // passing UTC directly biases the angle by up to ~13.5 arcsec.
    return iauEra00(astro_mount::core::utcToUt1Jd(jd), 0.0);
}

void AstronomicalCalculations::setDut1Seconds(double dut1_seconds) {
    astro_mount::core::setDut1Seconds(dut1_seconds);
}

double AstronomicalCalculations::getDut1Seconds() {
    return astro_mount::core::getDut1Seconds();
}

bool AstronomicalCalculations::dut1IsValid(double dut1_seconds) {
    return astro_mount::core::dut1IsValid(dut1_seconds);
}

double AstronomicalCalculations::calculateGAST(double jd_utc) {
    return astro_mount::core::calculateGAST(jd_utc);
}

double AstronomicalCalculations::calculateGAST(double jd_utc, double dut1_seconds) {
    return astro_mount::core::calculateGAST(jd_utc, dut1_seconds);
}

double AstronomicalCalculations::calculateGMST(double jd) {
    // Delegated to the shared header so the controller and the INDI driver use
    // the SAME sidereal-time source (see core/sidereal_time.h).  The input is
    // UTC; the header converts it to UT1/TT using the configured DUT1 and the
    // SOFA leap-second table.
    return astro_mount::core::calculateGMST(jd);
}

double AstronomicalCalculations::calculateGMST(double jd, double dut1_seconds) {
    return astro_mount::core::calculateGMST(jd, dut1_seconds);
}

double AstronomicalCalculations::calculateLST(double jd, double longitude) {
    // Local Apparent Sidereal Time: GAST + longitude.  Mean sidereal time is
    // intentionally NOT used here: the equation of the equinoxes is up to
    // ~16 arcsec, which would bias every HA/slew/flip computed from this value.
    return astro_mount::core::calculateLST(jd, longitude);
}

double AstronomicalCalculations::calculateParallacticAngle(double ra, double dec, double jd, double latitude) {
    // NaN/Inf guard on all inputs
    if (!std::isfinite(ra) || !std::isfinite(dec) ||
        !std::isfinite(jd) || !std::isfinite(latitude)) {
        return 0.0;
    }
    
    // Convert to radians
    double ra_rad = ra * 15.0 * D2R;
    double dec_rad = dec * D2R;
    double lat_rad = latitude * D2R;
    
    // Get Local Sidereal Time
    double lst = calculateLST(jd, pimpl->longitude) * 15.0 * D2R;
    double ha = lst - ra_rad;
    
    // Calculate parallactic angle.
    // Formula: q = atan2(sin(HA), tan(lat) * cos(dec) - sin(dec) * cos(HA))
    //
    // Singularity protection:
    //   tan(lat_rad) → ±∞ when latitude → ±90° (poles). While atan2()
    //   handles Inf gracefully (returns ±π/2), the intermediate tan()
    //   value is undefined at exactly ±90°. Clamp latitude to ±89.999°
    //   to avoid the polar singularity entirely.
    const double MAX_LAT_RAD = (89.999 * M_PI / 180.0);
    if (std::abs(lat_rad) > MAX_LAT_RAD) {
        lat_rad = std::copysign(MAX_LAT_RAD, lat_rad);
    }
    
    double q = std::atan2(std::sin(ha), std::tan(lat_rad) * std::cos(dec_rad) - std::sin(dec_rad) * std::cos(ha));
    
    // Guard against NaN from atan2 (should not happen with finite inputs,
    // but protect against edge cases like denormalized intermediates)
    if (!std::isfinite(q)) {
        return 0.0;
    }
    
    return q * R2D;
}

double AstronomicalCalculations::calculateAirmass(double altitude) {
    // Simple airmass approximation (Young 1994)
    if (altitude <= 0) return 999.0;
    
    double alt_rad = altitude * D2R;
    double secz = 1.0 / cos(M_PI/2.0 - alt_rad);  // secant of zenith distance
    
    // More accurate formula for low altitudes
    if (altitude < 10.0) {
        secz = 1.0 / (sin(alt_rad) + 0.50572 * pow(altitude + 6.07995, -1.636));
    }
    
    return secz;
}

double AstronomicalCalculations::calculateBarycentricCorrection(double ra, double dec, double jd) {
    // Ephemerides use TT; Earth rotation uses UT1.
    const double jd_tt = astro_mount::core::utcToTtJd(jd);
    const double jd_ut1 = astro_mount::core::utcToUt1Jd(jd);

    // Step 1: Get Earth's position and velocity in the Solar System Barycenter frame
    double pvh[2][3], pvb[2][3];
    int epv_status = iauEpv00(jd_tt, 0.0, pvh, pvb);
    
    if (epv_status != 0) {
        // Ephemeris calculation failed; return zero correction
        return 0.0;
    }
    
    // Step 2: Get observer's geodetic location
    double lat, lon, height;
    {
        std::lock_guard<std::mutex> lock(pimpl->env_mutex_);
        lat = pimpl->latitude;
        lon = pimpl->longitude;
        height = pimpl->altitude;
    }
    
    // Step 3: Compute Earth Rotation Angle for observer velocity
    double era = iauEra00(jd_ut1, 0.0);
    
    // Step 4: Compute observer's geocentric position and velocity (AU, AU/day)
    // using SOFA's iauPvtob function.
    // xp, yp (polar motion) and sp (TIO locator) are set to 0 for approximation.
    double pvobs[2][3];
    iauPvtob(lon * D2R, lat * D2R, height, 0.0, 0.0, 0.0, era, pvobs);
    
    // Step 5: Total observer velocity relative to barycenter =
    //         Earth barycentric velocity + observer geocentric velocity
    double v_obs_bary[3];
    for (int i = 0; i < 3; i++) {
        v_obs_bary[i] = pvb[1][i] + pvobs[1][i];  // AU/day
    }
    
    // Step 6: Compute unit vector toward target star from RA/Dec
    double ra_rad = ra * 15.0 * D2R;   // hours → degrees → radians
    double dec_rad = dec * D2R;         // degrees → radians
    double s_unit[3];
    iauS2c(ra_rad, dec_rad, s_unit);
    
    // Step 7: Barycentric correction = -(v_obs_bary · s_unit)
    // v_obs_bary is in AU/day. Convert to km/s:
    //   1 AU = 149597870.7 km
    //   1 day = 86400 s
    //   AU/day * 149597870.7 / 86400 = km/s
    const double AU_KM = 149597870.7;
    const double DAY_S = 86400.0;
    const double AUDAY_TO_KMS = AU_KM / DAY_S;
    
    double dot = 0.0;
    for (int i = 0; i < 3; i++) {
        dot += v_obs_bary[i] * s_unit[i];
    }
    
    return -dot * AUDAY_TO_KMS;  // km/s
}

std::pair<double, double> AstronomicalCalculations::applyProperMotion(double ra0, double dec0,
                                                                      double pmRa, double pmDec,
                                                                      double epoch0, double epoch1) {
    // Convert to radians
    double ra_rad = ra0 * 15.0 * D2R;
    double dec_rad = dec0 * D2R;
    
    // Convert proper motion to radians/year
    // NOTE: pmRa is in arcsec/year (angular measure along RA direction).
    // Conversion: arcsec -> deg -> rad. No /15 factor needed since we're
    // converting to radians, not hours. The cos(dec) division below handles
    // the RA-to-angular conversion.
    double pm_ra_rad = pmRa / 3600.0 * D2R;  // arcsec/year to rad/year
    double pm_dec_rad = pmDec / 3600.0 * D2R;       // arcsec/year to rad/year
    
    // Time difference in years
    double dt_years = (epoch1 - epoch0) / 365.25;
    
    // Apply proper motion.
    // NUMERICAL STABILITY FIX: guard the 1/cos(δ) factor near the celestial poles
    // (cos(δ)→0 as |δ|→90°). Without the clamp the RA proper-motion projection
    // diverges at high declinations. Clamp to cos(85°)≈0.087 (max amplification
    // ~11.5×), matching the guard used in applyGuiderCorrection().
    double cos_dec = std::cos(dec_rad);
    if (std::abs(cos_dec) < 0.087) cos_dec = std::copysign(0.087, cos_dec);
    double ra1 = ra_rad + pm_ra_rad * dt_years / cos_dec;
    double dec1 = dec_rad + pm_dec_rad * dt_years;
    
    // Normalize RA
    ra1 = iauAnp(ra1);
    
    // Convert back to hours/degrees
    return {ra1 * R2D / 15.0, dec1 * R2D};
}

} // namespace core
} // namespace astro_mount