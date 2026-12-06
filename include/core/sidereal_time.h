#pragma once

#include <atomic>
#include <cmath>
#include <sofa.h>

namespace astro_mount {
namespace core {

/**
 * @brief Process-wide DUT1 = UT1 - UTC [seconds].
 *
 * UT1 is the Earth-rotation time scale that the sidereal-time formulas
 * actually require.  UTC differs from UT1 by at most 0.9 s (IERS keeps
 * |DUT1| <= 0.9 s with leap seconds), i.e. up to ~13.5 arcsec of sidereal
 * angle.  The value should be taken from IERS Bulletin A / finals2000A and
 * updated whenever it changes appreciably; 0.0 is a safe default that leaves
 * the residual bounded but not sub-arcsecond.
 */
inline std::atomic<double>& defaultDut1Storage() noexcept {
    static std::atomic<double> value{0.0};
    return value;
}

inline void setDut1Seconds(double dut1_seconds) noexcept {
    defaultDut1Storage().store(dut1_seconds, std::memory_order_relaxed);
}

inline double getDut1Seconds() noexcept {
    return defaultDut1Storage().load(std::memory_order_relaxed);
}

/// IERS keeps |UT1 - UTC| <= 0.9 s; larger values mean a bad configuration.
inline bool dut1IsValid(double dut1_seconds) noexcept {
    return std::isfinite(dut1_seconds) && std::fabs(dut1_seconds) <= 0.9;
}

/// UTC converted to the two time scales required by the SOFA sidereal models.
struct TimeScales {
    double ut1_jd{0.0};   ///< UT1 Julian Date (Earth rotation; GAST/GMST/ERA)
    double tt_jd{0.0};    ///< TT Julian Date (precession/nutation/ephemerides)
    bool from_leap_table{false}; ///< true when SOFA's leap-second table was usable
};

/**
 * @brief Convert a UTC Julian Date to UT1 and TT.
 *
 * Uses SOFA's leap-second table (iauUtctai/iauTaitt) and applies DUT1
 * (iauUtcut1).  For dates outside the table the function falls back to the
 * current TAI-UTC offset (37 s in 2017-2026, i.e. TT-UTC = 69.184 s) and to
 * ut1 = utc + dut1, so it never fails; from_leap_table reports which path ran.
 */
inline TimeScales utcToTimeScales(double jd_utc, double dut1_seconds) {
    TimeScales ts;
    if (!std::isfinite(jd_utc) || !std::isfinite(dut1_seconds)) {
        return ts;
    }

    // Two-part JD keeps the UTC->TAI->TT arithmetic precise.
    const double utc1 = std::floor(jd_utc);
    const double utc2 = jd_utc - utc1;

    double ut11 = 0.0, ut12 = 0.0;
    double tai1 = 0.0, tai2 = 0.0;
    double tt1 = 0.0, tt2 = 0.0;

    const int ut1_status = iauUtcut1(utc1, utc2, dut1_seconds, &ut11, &ut12);
    const int tai_status = iauUtctai(utc1, utc2, &tai1, &tai2);
    int tt_status = -1;
    if (tai_status >= 0) {
        tt_status = iauTaitt(tai1, tai2, &tt1, &tt2);
    }

    // SOFA returns +1 for a "dubious year" (outside the leap-second table's
    // validity window) but still computes the value; only negative status is
    // an error.
    if (ut1_status >= 0) {
        ts.ut1_jd = ut11 + ut12;
    } else {
        ts.ut1_jd = jd_utc + dut1_seconds / 86400.0;
    }

    if (tt_status >= 0) {
        ts.tt_jd = tt1 + tt2;
    } else {
        // TT - UTC = (TAI - UTC) + 32.184 s; TAI - UTC = 37 s since 2017.
        ts.tt_jd = jd_utc + 69.184 / 86400.0;
    }

    ts.from_leap_table = (tai_status >= 0);
    return ts;
}

/// Split a JD into two parts for the SOFA two-part time arguments.
inline void splitJd(double jd, double& d1, double& d2) {
    d1 = std::floor(jd);
    d2 = jd - d1;
}

inline double normalizeHours(double hours) {
    hours = std::fmod(hours, 24.0);
    if (hours < 0.0) hours += 24.0;
    return hours;
}

/**
 * @brief Greenwich Apparent Sidereal Time (IAU 2006/2000A) [hours, 0-24).
 *
 * GAST = GMST + equation of the equinoxes.  The equation of the equinoxes is
 * up to ~16 arcsec (~1.1 s of time); using mean sidereal time for the hour
 * angle while other transforms use apparent time biases pointing and the
 * meridian-flip timing by that amount.
 */
inline double calculateGAST(double jd_utc, double dut1_seconds) {
    const TimeScales ts = utcToTimeScales(jd_utc, dut1_seconds);
    double ut11, ut12, tt1, tt2;
    splitJd(ts.ut1_jd, ut11, ut12);
    splitJd(ts.tt_jd, tt1, tt2);
    const double gast_rad = iauGst06a(ut11, ut12, tt1, tt2);
    return normalizeHours(gast_rad * (12.0 / M_PI));
}

/// GAST using the process-wide DUT1.
inline double calculateGAST(double jd_utc) {
    return calculateGAST(jd_utc, getDut1Seconds());
}

/**
 * @brief Greenwich Mean Sidereal Time (IAU 2006) [hours, 0-24).
 *
 * Kept for diagnostics/tests; the control path must use GAST.
 */
inline double calculateGMST(double jd_utc, double dut1_seconds) {
    const TimeScales ts = utcToTimeScales(jd_utc, dut1_seconds);
    double ut11, ut12, tt1, tt2;
    splitJd(ts.ut1_jd, ut11, ut12);
    splitJd(ts.tt_jd, tt1, tt2);
    const double gmst_rad = iauGmst06(ut11, ut12, tt1, tt2);
    return normalizeHours(gmst_rad * (12.0 / M_PI));
}

/// GMST using the process-wide DUT1.
inline double calculateGMST(double jd_utc) {
    return calculateGMST(jd_utc, getDut1Seconds());
}

/**
 * @brief Local Apparent Sidereal Time [hours, 0-24).
 * @param jd_utc     Julian Date in UTC (as produced by getCurrentJulianDate()).
 * @param longitude  Observer longitude in degrees East.
 * @param dut1_seconds  UT1 - UTC [s].
 */
inline double calculateLST(double jd_utc, double longitude, double dut1_seconds) {
    return normalizeHours(calculateGAST(jd_utc, dut1_seconds) + longitude / 15.0);
}

/// LAST using the process-wide DUT1.
inline double calculateLST(double jd_utc, double longitude) {
    return calculateLST(jd_utc, longitude, getDut1Seconds());
}

/// UTC -> UT1 Julian Date using the process-wide DUT1.
inline double utcToUt1Jd(double jd_utc) {
    return utcToTimeScales(jd_utc, getDut1Seconds()).ut1_jd;
}

/// UTC -> TT Julian Date.
inline double utcToTtJd(double jd_utc) {
    return utcToTimeScales(jd_utc, getDut1Seconds()).tt_jd;
}

} // namespace core
} // namespace astro_mount
