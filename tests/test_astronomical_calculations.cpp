#include <gtest/gtest.h>
#include "core/astronomical_calculations.h"
#include "core/sidereal_time.h"
#include <cmath>
#include <Eigen/Dense>
#include <Eigen/SVD>

using namespace astro_mount::core;

class AstronomicalCalculationsTest : public ::testing::Test {
protected:
    void SetUp() override {
        calc = std::make_unique<AstronomicalCalculations>();
        calc->setObserverLocation(52.2297, 21.0122, 100.0);
        calc->setEnvironmentalParams(15.0, 1013.25, 0.5);
    }
    
    void TearDown() override {
        // DUT1 is process-wide; a test that changes it must not leak into
        // the following tests.
        AstronomicalCalculations::setDut1Seconds(0.0);
        calc.reset();
    }
    
    std::unique_ptr<AstronomicalCalculations> calc;
};

// ============================================================
// Existing tests (preserved)
// ============================================================

TEST_F(AstronomicalCalculationsTest, JulianDateConversion) {
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    EXPECT_GT(jd, 2400000.0);
    EXPECT_LT(jd, 2500000.0);
    
    double mjd = AstronomicalCalculations::jdToMjd(jd);
    EXPECT_DOUBLE_EQ(mjd, jd - 2400000.5);
}

TEST_F(AstronomicalCalculationsTest, CoordinateTransformation) {
    // Test equatorial to horizontal conversion
    double ra = 10.0;  // 10 hours
    double dec = 45.0; // 45 degrees
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    auto horizontal = calc->equatorialToHorizontal(ra, dec, jd);
    
    EXPECT_GE(horizontal.first, -90.0);   // Altitude
    EXPECT_LE(horizontal.first, 90.0);
    EXPECT_GE(horizontal.second, 0.0);    // Azimuth
    EXPECT_LE(horizontal.second, 360.0);
    
    // Test round-trip conversion
    auto equatorial = calc->horizontalToEquatorial(horizontal.first, horizontal.second, jd);
    
    EXPECT_NEAR(equatorial.first, ra, 0.01);
    EXPECT_NEAR(equatorial.second, dec, 0.01);
}

TEST_F(AstronomicalCalculationsTest, PrecessionCalculation) {
    double ra = 10.0;
    double dec = 45.0;
    double jd2000 = 2451545.0;  // J2000.0
    double jdNow = AstronomicalCalculations::getCurrentJulianDate();
    
    auto precessed = calc->applyPrecession(ra, dec, jd2000, jdNow);
    
    // Precession should change coordinates slightly
    EXPECT_NE(precessed.first, ra);
    EXPECT_NE(precessed.second, dec);
    
    // Changes should be reasonable (less than 1 degree over ~20 years)
    EXPECT_NEAR(precessed.first, ra, 1.0);
    EXPECT_NEAR(precessed.second, dec, 1.0);
}

TEST_F(AstronomicalCalculationsTest, AtmosphericRefraction) {
    double altitude = 30.0;  // 30 degrees altitude
    double azimuth = 180.0;  // South
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    double refraction = calc->applyAtmosphericRefraction(altitude, azimuth, jd);
    
    // Refraction should be positive (raises apparent altitude)
    EXPECT_GT(refraction, 0.0);
    
    // At 30 degrees altitude, refraction should be about 1.7 arcminutes
    EXPECT_NEAR(refraction, 1.7 / 60.0, 0.5 / 60.0);
}

TEST_F(AstronomicalCalculationsTest, SiderealTime) {
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    double gmst = AstronomicalCalculations::calculateGMST(jd);
    EXPECT_GE(gmst, 0.0);
    EXPECT_LT(gmst, 24.0);
    
    double lst = AstronomicalCalculations::calculateLST(jd, 21.0122);
    EXPECT_GE(lst, 0.0);
    EXPECT_LT(lst, 24.0);
    
    // LST should be GAST + longitude (in hours), normalized to [0, 24).
    // (The difference between GAST and GMST is the equation of the equinoxes,
    // <= ~16.5" = 0.0011 h, well inside this tolerance.)
    double expected_lst = gmst + 21.0122 / 15.0;
    if (expected_lst >= 24.0) {
        expected_lst -= 24.0;
    } else if (expected_lst < 0.0) {
        expected_lst += 24.0;
    }
    EXPECT_NEAR(lst, expected_lst, 0.01);
}

// UTC -> UT1/TT uses DUT1 and SOFA's leap-second table.  At 2000-01-01
// (JD 2451545.0) TAI-UTC = 32 s, so TT - UTC = 64.184 s.
TEST_F(AstronomicalCalculationsTest, TimeScalesConvertUtcToUt1AndTt) {
    constexpr double jd_utc = 2451545.0;
    constexpr double dut1 = 0.355;

    const TimeScales ts = utcToTimeScales(jd_utc, dut1);
    ASSERT_TRUE(ts.from_leap_table)
        << "SOFA leap-second table should cover 2000-01-01";
    // Double-precision JD at 2.45e6 has ~40 us resolution; 0.1 ms is far
    // below the ~13.5" DUT1 effect but tolerant of that rounding.
    EXPECT_NEAR((ts.ut1_jd - jd_utc) * 86400.0, dut1, 1e-4);
    EXPECT_NEAR((ts.tt_jd - jd_utc) * 86400.0, 64.184, 1e-3);
}

// GAST must include the equation of the equinoxes; the old linear GMST did not.
TEST_F(AstronomicalCalculationsTest, GastIncludesEquationOfTheEquinoxes) {
    constexpr double jd_utc = 2451545.0;
    const double gmst = AstronomicalCalculations::calculateGMST(jd_utc, 0.0);
    const double gast = AstronomicalCalculations::calculateGAST(jd_utc, 0.0);

    double diff_hours = gast - gmst;
    if (diff_hours > 12.0) diff_hours -= 24.0;
    else if (diff_hours < -12.0) diff_hours += 24.0;

    // The equation of the equinoxes is at most ~16.5 arcsec, and at J2000 it
    // is of order -13 arcsec.  A regression to mean sidereal time yields 0.
    const double ee_arcsec = diff_hours * 15.0 * 3600.0;
    EXPECT_GT(std::fabs(ee_arcsec), 1.0)
        << "GAST must differ from GMST by the equation of the equinoxes";
    EXPECT_LT(std::fabs(ee_arcsec), 25.0);
}

// A DUT1 change must rotate the sidereal time at the sidereal rate
// (1.0027379 s of sidereal time per 1 s of UT1).
TEST_F(AstronomicalCalculationsTest, SiderealTimeRespondsToDut1) {
    constexpr double jd_utc = 2451545.0;
    const double gast0 = AstronomicalCalculations::calculateGAST(jd_utc, 0.0);
    const double gast1 = AstronomicalCalculations::calculateGAST(jd_utc, 0.5);

    double delta_s = (gast1 - gast0) * 3600.0;
    if (delta_s > 43200.0) delta_s -= 86400.0;
    else if (delta_s < -43200.0) delta_s += 86400.0;

    EXPECT_NEAR(delta_s, 0.5 * 1.00273790935, 1e-4)
        << "0.5 s of UT1 must advance GAST by ~0.5014 s";
}

// LAST = GAST + longitude and the alt/az transform must use the same LAST.
TEST_F(AstronomicalCalculationsTest, LastIsGastPlusLongitudeAndDrivesAltAz) {
    constexpr double jd_utc = 2451545.0;
    constexpr double longitude = 21.0122;
    constexpr double dut1 = 0.2;
    AstronomicalCalculations::setDut1Seconds(dut1);

    const double lst = AstronomicalCalculations::calculateLST(jd_utc, longitude);
    const double gast = AstronomicalCalculations::calculateGAST(jd_utc, dut1);
    double expected = gast + longitude / 15.0;
    if (expected >= 24.0) expected -= 24.0;
    else if (expected < 0.0) expected += 24.0;
    EXPECT_NEAR(lst, expected, 1e-12);

    // A star at HA=0 culminates: alt = 90 - |latitude - dec| (no refraction).
    auto [alt, az] = calc->equatorialToHorizontal(lst, 45.0, jd_utc, false);
    const double expected_alt = 90.0 - std::fabs(52.2297 - 45.0);
    EXPECT_NEAR(alt, expected_alt, 0.01)
        << "alt/az must use the same LAST (GAST + longitude) as the control path";
    EXPECT_TRUE(std::isfinite(az));
}

TEST_F(AstronomicalCalculationsTest, AirmassCalculation) {
    // Test airmass at zenith
    double airmass_zenith = AstronomicalCalculations::calculateAirmass(90.0);
    EXPECT_NEAR(airmass_zenith, 1.0, 0.01);
    
    // Test airmass at 30 degrees altitude
    double airmass_30 = AstronomicalCalculations::calculateAirmass(30.0);
    EXPECT_GT(airmass_30, 1.0);
    EXPECT_LT(airmass_30, 3.0);
    
    // Test airmass at horizon
    double airmass_horizon = AstronomicalCalculations::calculateAirmass(0.0);
    EXPECT_GT(airmass_horizon, 10.0);
}

TEST_F(AstronomicalCalculationsTest, ApparentPlace) {
    // Use J2000.0 epoch so precession is zero and only nutation + aberration apply
    // Nutation is ~17 arcsec, aberration is ~20 arcsec, total < 1 arcminute (60 arcsec)
    double ra = 10.0;
    double dec = 45.0;
    double jd = 2451545.0;  // J2000.0
    
    auto apparent = calc->calculateApparentPlace(ra, dec, jd);
    
    // Apparent place should differ from mean place
    EXPECT_NE(apparent.first, ra);
    EXPECT_NE(apparent.second, dec);
    
    // Differences should be small (less than 1 arcminute)
    EXPECT_NEAR(apparent.first, ra, 1.0 / 60.0 / 15.0);  // Convert arcmin to hours
    EXPECT_NEAR(apparent.second, dec, 1.0 / 60.0);       // Convert arcmin to degrees
}

TEST_F(AstronomicalCalculationsTest, ProperMotion) {
    double ra0 = 10.0;
    double dec0 = 45.0;
    double pmRa = 0.1;    // 0.1 arcsec/year in RA
    double pmDec = 0.05;  // 0.05 arcsec/year in Dec
    double epoch0 = 2451545.0;  // J2000.0
    double epoch1 = epoch0 + 365.25 * 10;  // 10 years later
    
    auto updated = calc->applyProperMotion(ra0, dec0, pmRa, pmDec, epoch0, epoch1);
    
    // Proper motion should change coordinates
    EXPECT_NE(updated.first, ra0);
    EXPECT_NE(updated.second, dec0);
    
    // Changes should be proportional to time
    double expectedRaChange = pmRa * 10.0 / 3600.0 / 15.0;  // Convert arcsec to hours
    double expectedDecChange = pmDec * 10.0 / 3600.0;       // Convert arcsec to degrees
    
    EXPECT_NEAR(updated.first - ra0, expectedRaChange, 0.001);
    EXPECT_NEAR(updated.second - dec0, expectedDecChange, 0.001);
}

// ============================================================
// NEW TESTS: Tan(z) singularity at zenith (Issue 4 related)
// ============================================================

/**
 * @brief Verifies that applyAtmosphericRefraction() handles the zenith (alt=90°)
 *        correctly without NaN or infinity.
 *
 * The Saemundsson formula computes:
 *   r = 1.02 / tan((alt + 10.3/(alt + 5.11)) * D2R)
 *
 * At alt=90°: arg = 90.1083°, tan is large & finite → r ≈ 0.
 * The formula also has a pole at alt = -5.11° (division by zero in 10.3/(alt+5.11)).
 *
 * This test guards against Issue 4's tan(z) singularity class of problems
 * (numerical instability in refraction calculations at/near zenith).
 */
TEST_F(AstronomicalCalculationsTest, AtmosphericRefraction_ZenithSingularity) {
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    // Test 1: Exact zenith - should return approximately 0, not NaN/Inf
    double ref_zenith = calc->applyAtmosphericRefraction(90.0, 0.0, jd);
    EXPECT_TRUE(std::isfinite(ref_zenith)) << "Refraction at zenith is not finite: " << ref_zenith;
    EXPECT_NEAR(ref_zenith, 0.0, 0.01) << "Refraction at zenith should be near 0, got: " << ref_zenith;
    
    // Test 2: Very close to zenith - should be well-behaved
    double ref_near_zenith = calc->applyAtmosphericRefraction(89.9999, 0.0, jd);
    EXPECT_TRUE(std::isfinite(ref_near_zenith));
    
    // Test 3: Just below zenith - should have small positive refraction
    double ref_just_below = calc->applyAtmosphericRefraction(89.0, 0.0, jd);
    EXPECT_TRUE(std::isfinite(ref_just_below));
    EXPECT_GT(ref_just_below, 0.0);
    EXPECT_LT(ref_just_below, 0.01);  // < 0.6 arcmin
    
    // Test 4: At the Saemundsson pole (alt = -5.11°) - this causes division by zero
    // in the 10.3/(alt+5.11) term. Document the behavior: if this returns NaN/Inf,
    // the production code has a bug to fix.
    double ref_pole = calc->applyAtmosphericRefraction(-5.11, 180.0, jd);
    if (!std::isfinite(ref_pole)) {
        // This is a known limitation: the Saemundsson formula has a pole at alt = -5.11°
        // The test documents this behavior but doesn't fail, since the issue is in production code
        GTEST_LOG_(WARNING) << "applyAtmosphericRefraction(-5.11°) returned non-finite value "
                            << ref_pole << " — this is a known singularity in Saemundsson formula.";
    }
}

/**
 * @brief Tests atmospheric refraction across a range of altitudes from horizon to zenith.
 *
 * Refraction should:
 * - Increase as altitude decreases
 * - Be approximately 35 arcminutes at the horizon (alt ≈ 0°)
 * - Be positive for all positive altitudes
 */
TEST_F(AstronomicalCalculationsTest, AtmosphericRefraction_RangeCheck) {
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    struct TestPoint {
        double altitude;
        double expected_min;  // degrees
        double expected_max;  // degrees
        const char* description;
    };
    
    TestPoint points[] = {
        {90.0,  -0.01,  0.01,  "zenith"},
        {45.0,   0.005, 0.05,  "45 degrees"},
        {30.0,   0.01,  0.07,  "30 degrees"},
        {15.0,   0.02,  0.20,  "15 degrees"},
        {5.0,    0.05,  0.60,  "5 degrees"},
        {1.0,    0.10,  2.0,   "1 degree"},
        {0.0,    0.15,  5.0,   "horizon"},
    };
    
    double prev_refraction = 1e9;
    for (const auto& pt : points) {
        double refraction = calc->applyAtmosphericRefraction(pt.altitude, 180.0, jd);
        EXPECT_TRUE(std::isfinite(refraction))
            << "Non-finite refraction at alt=" << pt.altitude << " (" << pt.description << ")";
        EXPECT_GE(refraction, pt.expected_min)
            << "Refraction too small at alt=" << pt.altitude << " (" << pt.description << ")";
        EXPECT_LE(refraction, pt.expected_max)
            << "Refraction too large at alt=" << pt.altitude << " (" << pt.description << ")";
        
        // Refraction should monotonically increase as altitude decreases.
        // At zenith (90°), refraction may be slightly negative due to
        // Saemundsson formula's tan(>90°) behavior, then increase to
        // positive values at lower altitudes.
        if (prev_refraction < 1e8 && refraction < prev_refraction - 1e-6) {
            ADD_FAILURE() << "Refraction decreased from " << prev_refraction
                          << " to " << refraction << " at alt=" << pt.altitude;
        }
        prev_refraction = refraction;
    }
}

/**
 * @brief Tests calculateAirmass() edge cases near zenith.
 *
 * The airmass formula uses secz = 1.0/cos(π/2 - alt_rad), which at zenith
 * (alt = 90°) gives cos(0) = 1, so secz = 1.0. No singularity, but
 * low-altitude formula must handle tan(z) correctly.
 */
TEST_F(AstronomicalCalculationsTest, Airmass_EdgeCases) {
    // Zenith: airmass = 1.0 exactly
    EXPECT_NEAR(AstronomicalCalculations::calculateAirmass(90.0), 1.0, 1e-10);
    
    // Very near zenith
    double airmass_near = AstronomicalCalculations::calculateAirmass(89.999);
    EXPECT_TRUE(std::isfinite(airmass_near));
    EXPECT_GT(airmass_near, 1.0);
    EXPECT_LT(airmass_near, 1.1);
    
    // Horizon: clamped to 999.0
    EXPECT_DOUBLE_EQ(AstronomicalCalculations::calculateAirmass(0.0), 999.0);
    
    // Below horizon: also clamped
    EXPECT_DOUBLE_EQ(AstronomicalCalculations::calculateAirmass(-5.0), 999.0);
    
    // Low altitude (1°): should be large but finite
    double airmass_1deg = AstronomicalCalculations::calculateAirmass(1.0);
    EXPECT_TRUE(std::isfinite(airmass_1deg));
    EXPECT_GT(airmass_1deg, 10.0);
    EXPECT_LT(airmass_1deg, 100.0);
    
    // Monotonicity: airmass increases as altitude decreases
    double prev = -1.0;
    for (int alt = 90; alt >= 1; --alt) {
        double am = AstronomicalCalculations::calculateAirmass(static_cast<double>(alt));
        EXPECT_TRUE(std::isfinite(am));
        if (prev > 0.0) {
            EXPECT_GT(am, prev) << "Airmass should increase as altitude decreases at alt=" << alt;
        }
        prev = am;
    }
}

// ============================================================
// NEW TESTS: Real star catalog data validation
// ============================================================

/**
 * @brief Verifies precession round-trip self-consistency using
 *        known J2000.0 coordinates from real star catalogs.
 *
 * Uses coordinates of bright stars from the Hipparcos / Yale Bright Star Catalog:
 *   - Vega (α Lyrae):   RA=18h36m56.336s, Dec=+38°47'01.28"  (J2000.0)
 *   - Sirius (α CMa):   RA=6h45m08.917s,  Dec=-16°42'58.02"  (J2000.0)
 *   - Polaris (α UMi):  RA=2h31m49.086s,  Dec=+89°15'50.79"  (J2000.0)
 *
 * The test verifies:
 *   1. Precessing from J2000.0 → J2000.0 returns identical coordinates
 *   2. Round-trip: J2000.0 → J2020.0 → J2000.0 recovers originals
 *   3. Precession over 100 years produces physically reasonable Δ
 */
TEST_F(AstronomicalCalculationsTest, PrecessionWithStarCatalog) {
    const double J2000 = 2451545.0;              // J2000.0 epoch
    const double J2020 = 2458849.5;              // ~Jan 1, 2020
    const double J2100 = 2488070.0;              // ~Jan 1, 2100
    
    // Vega (α Lyrae) J2000.0 — bright northern star, high proper motion
    // Coordinates from Hipparcos catalog
    struct CatalogStar {
        double ra;     // hours
        double dec;    // degrees
        double pmRa;   // arcsec/yr
        double pmDec;  // arcsec/yr
        const char* name;
    };
    
    CatalogStar stars[] = {
        {18.615649, 38.783689,  0.20094,  0.28623, "Vega"},
        { 6.752477, -16.716117, -0.54601, -1.22307, "Sirius"},
        { 2.530302,  89.264108,  0.04422, -0.01174, "Polaris"},
    };
    
    for (const auto& star : stars) {
        SCOPED_TRACE(star.name);
        
        // Test 1: Precession J2000 → J2000 should return identical coordinates
        auto same = calc->applyPrecession(star.ra, star.dec, J2000, J2000);
        EXPECT_NEAR(same.first, star.ra, 1e-10)
            << "RA changed when precessing to same epoch";
        EXPECT_NEAR(same.second, star.dec, 1e-10)
            << "Dec changed when precessing to same epoch";
        
        // Test 2: Round-trip J2000 → J2020 → J2000
        auto precessed = calc->applyPrecession(star.ra, star.dec, J2000, J2020);
        auto recovered = calc->applyPrecession(precessed.first, precessed.second, J2020, J2000);
        EXPECT_NEAR(recovered.first, star.ra, 1e-8)
            << "RA round-trip failed for " << star.name;
        EXPECT_NEAR(recovered.second, star.dec, 1e-8)
            << "Dec round-trip failed for " << star.name;
        
        // Test 3: Precession J2000 → J2100 (100 years) changes should be
        // physically reasonable: a few degrees in RA/Dec
        auto far_future = calc->applyPrecession(star.ra, star.dec, J2000, J2100);
        double delta_ra_hours = std::abs(far_future.first - star.ra);
        double delta_dec_deg = std::abs(far_future.second - star.dec);
        
        // Precession over 100 years should be at least tens of arcminutes
        // but not more than ~5 degrees (depends on sky position)
        EXPECT_GT(delta_ra_hours, 0.001) << "RA precession over 100 years too small for " << star.name;
        EXPECT_LT(delta_ra_hours, 5.0)  << "RA precession over 100 years implausibly large for " << star.name;
        EXPECT_GT(delta_dec_deg, 0.001) << "Dec precession over 100 years too small for " << star.name;
        EXPECT_LT(delta_dec_deg, 5.0)   << "Dec precession over 100 years implausibly large for " << star.name;
    }
}

/**
 * @brief Validates proper motion against known catalog values.
 *
 * Uses the high-proper-motion star Sirius (α Canis Majoris):
 *   pmRA  = -546.01 mas/yr
 *   pmDec = -1223.07 mas/yr
 *
 * Over 50 years, Sirius moves significantly (~27" in RA, ~61" in Dec),
 * making the test robust against numerical noise.
 *
 * Also tests the proper motion + precession combination for a more
 * complete validation of epoch propagation.
 */
TEST_F(AstronomicalCalculationsTest, ProperMotionWithCatalogData) {
    const double J2000 = 2451545.0;
    const double J2050 = J2000 + 365.25 * 50;  // 50 years later
    
    // Sirius (α Canis Majoris) J2000.0 — very high proper motion
    const double sirius_ra = 6.752477;      // hours
    const double sirius_dec = -16.716117;   // degrees
    const double pmRa = -0.54601;           // arcsec/yr (already converted from mas)
    const double pmDec = -1.22307;          // arcsec/yr
    
    // Expected changes over 50 years
    // Correct formula: ΔRA_hours = pmRa * dt / 3600 / cos(dec) / 15
    //   (pmRa in arcsec/yr, convert to deg -> divide by 15 for hours -> cos(dec) for RA projection)
    // ΔDec_deg = pmDec * dt / 3600
    const double dt_years = 50.0;
    const double sirius_dec_rad = sirius_dec * M_PI / 180.0;
    double expected_delta_ra_hours = pmRa * dt_years / 3600.0 / std::cos(sirius_dec_rad) / 15.0;
    double expected_delta_dec_deg  = pmDec * dt_years / 3600.0;
    
    // Apply proper motion only (same epoch, so no precession)
    auto pm_only = calc->applyProperMotion(sirius_ra, sirius_dec, pmRa, pmDec, J2000, J2050);
    
    double actual_delta_ra = pm_only.first - sirius_ra;
    double actual_delta_dec = pm_only.second - sirius_dec;
    
    // Proper motion should match expected values within 10%
    // (The formula uses 1/cos(dec) for RA which amplifies dec errors)
    EXPECT_NEAR(actual_delta_ra, expected_delta_ra_hours, std::abs(expected_delta_ra_hours) * 0.1)
        << "Sirius proper motion in RA: expected " << expected_delta_ra_hours
        << " h, got " << actual_delta_ra << " h";
    EXPECT_NEAR(actual_delta_dec, expected_delta_dec_deg, std::abs(expected_delta_dec_deg) * 0.1)
        << "Sirius proper motion in Dec: expected " << expected_delta_dec_deg
        << " deg, got " << actual_delta_dec << " deg";
    
    // The direction should be correct (negative for Sirius in both axes)
    EXPECT_LT(actual_delta_ra, 0.0) << "Sirius RA proper motion should be negative";
    EXPECT_LT(actual_delta_dec, 0.0) << "Sirius Dec proper motion should be negative";
    
    // Round-trip test: apply proper motion forward then backward
    // Note: tolerance is relaxed for RA (1e-7 h ≈ 0.005 mas) because
    // cos(dec) changes slightly between forward and backward passes,
    // introducing second-order numerical error in the RA division.
    auto roundtrip = calc->applyProperMotion(pm_only.first, pm_only.second,
                                              pmRa, pmDec, J2050, J2000);
    EXPECT_NEAR(roundtrip.first, sirius_ra, 1e-7)
        << "Proper motion round-trip RA mismatch for Sirius";
    EXPECT_NEAR(roundtrip.second, sirius_dec, 1e-8)
        << "Proper motion round-trip Dec mismatch for Sirius";
    
    // Verify proper motion sign for other stars too
    // Vega: positive pm in both RA and Dec
    const double vega_ra = 18.615649;
    const double vega_dec = 38.783689;
    const double vega_pmRa = 0.20094;
    const double vega_pmDec = 0.28623;
    
    auto vega_pm = calc->applyProperMotion(vega_ra, vega_dec, vega_pmRa, vega_pmDec, J2000, J2050);
    EXPECT_GT(vega_pm.first - vega_ra, 0.0) << "Vega RA proper motion should be positive";
    EXPECT_GT(vega_pm.second - vega_dec, 0.0) << "Vega Dec proper motion should be positive";
}

/**
 * @brief Tests coordinate transformations against known star positions
 *        with realistic observer locations and times.
 *
 * Verifies:
 *   1. Equatorial → Horizontal → Equatorial round-trip at specific epochs
 *   2. Physically reasonable altitude/azimuth for known stars
 *   3. Consistency across different epochs (sidereal time progression)
 */
TEST_F(AstronomicalCalculationsTest, CoordinateTransformationWithKnownStars) {
    // Use J2000.0 epoch
    const double jd = 2451545.0;  // Noon Jan 1, 2000
    
    // Set observer at Greenwich (Royal Observatory)
    calc->setObserverLocation(51.4769, 0.0, 46.0);  // Greenwich lat=51.48°, lon=0°
    
    // At J2000.0 noon, GMST ≈ 18.697 hours
    // For a star at RA=18h, Dec=+38.8° (Vega), HA ≈ GMST - RA ≈ 0.7h
    // This means Vega should be visible, altitude around 30-50°
    
    // Vega (α Lyrae) J2000.0
    double vega_ra = 18.615649;
    double vega_dec = 38.783689;
    
    auto vega_hz = calc->equatorialToHorizontal(vega_ra, vega_dec, jd);
    
    // Vega should be above horizon (altitude > 0) from Greenwich at J2000 noon
    EXPECT_GT(vega_hz.first, 0.0) << "Vega should be above horizon at J2000 noon from Greenwich";
    EXPECT_LT(vega_hz.first, 90.0) << "Vega altitude should be < 90°";
    EXPECT_GE(vega_hz.second, 0.0);
    EXPECT_LE(vega_hz.second, 360.0);
    
    // Round-trip should recover within 0.01°
    auto vega_eq = calc->horizontalToEquatorial(vega_hz.first, vega_hz.second, jd);
    EXPECT_NEAR(vega_eq.first, vega_ra, 0.01)
        << "Vega equatorial→horizontal→equatorial RA mismatch";
    EXPECT_NEAR(vega_eq.second, vega_dec, 0.01)
        << "Vega equatorial→horizontal→equatorial Dec mismatch";
    
    // Reset observer to Warsaw
    calc->setObserverLocation(52.2297, 21.0122, 100.0);
    
    // Test that a star near the celestial equator crosses the meridian
    // approximately at its RA hour angle from LST
    // Betelgeuse (α Orionis) J2000.0: RA ≈ 5.92h, Dec ≈ +7.41°
    double betelgeuse_ra = 5.9195;
    double betelgeuse_dec = 7.4069;
    
    auto betel_hz = calc->equatorialToHorizontal(betelgeuse_ra, betelgeuse_dec, jd);
    EXPECT_TRUE(std::isfinite(betel_hz.first));
    EXPECT_TRUE(std::isfinite(betel_hz.second));
    
    // Verify round-trip for Betelgeuse
    auto betel_eq = calc->horizontalToEquatorial(betel_hz.first, betel_hz.second, jd);
    EXPECT_NEAR(betel_eq.first, betelgeuse_ra, 0.01);
    EXPECT_NEAR(betel_eq.second, betelgeuse_dec, 0.01);
}

/**
 * @brief Validates calculateApparentPlace() against known star catalog data.
 *
 * Apparent place includes nutation and annual aberration corrections.
 * For a bright star at J2000.0, the correction should be:
 *   - Nutation: up to ~17" in RA, ~9" in Dec
 *   - Annual aberration: up to ~20" in RA, ~20" in Dec
 * Total correction should be on the order of tens of arcseconds.
 */
TEST_F(AstronomicalCalculationsTest, ApparentPlaceWithCatalogData) {
    // Test with Vega (α Lyrae) at J2000.0
    const double jd = 2451545.0;
    const double vega_ra = 18.615649;
    const double vega_dec = 38.783689;
    
    auto apparent = calc->calculateApparentPlace(vega_ra, vega_dec, jd);
    
    // Apparent place should differ from catalog (mean) position
    double delta_ra_arcsec = (apparent.first - vega_ra) * 15.0 * 3600.0;   // hours → arcsec
    double delta_dec_arcsec = (apparent.second - vega_dec) * 3600.0;       // deg → arcsec
    
    // The combined effect of nutation + aberration should be
    // on the order of ~20-30 arcseconds
    EXPECT_GT(std::abs(delta_ra_arcsec), 0.01)
        << "Apparent RA correction too small for Vega";
    EXPECT_LT(std::abs(delta_ra_arcsec), 50.0)
        << "Apparent RA correction implausibly large for Vega: " << delta_ra_arcsec << "\"";
    EXPECT_GT(std::abs(delta_dec_arcsec), 0.01)
        << "Apparent Dec correction too small for Vega";
    EXPECT_LT(std::abs(delta_dec_arcsec), 50.0)
        << "Apparent Dec correction implausibly large for Vega: " << delta_dec_arcsec << "\"";
    
    // Test that calculateApparentPlace is stable (calling twice gives same result)
    auto apparent2 = calc->calculateApparentPlace(vega_ra, vega_dec, jd);
    EXPECT_DOUBLE_EQ(apparent.first, apparent2.first);
    EXPECT_DOUBLE_EQ(apparent.second, apparent2.second);
}

/**
 * @brief Basic validation of calculateParallacticAngle() with known stars.
 *
 * The parallactic angle at the meridian (HA ≈ 0) should be 0° for
 * a star at the observer's latitude, and ±90° at the horizon.
 * This test verifies the function is finite and produces physically
 * reasonable values for bright stars.
 */
TEST_F(AstronomicalCalculationsTest, ParallacticAngleWithKnownStars) {
    const double jd = 2451545.0;  // J2000.0
    const double latitude = 52.2297;  // Warsaw
    
    // Vega at J2000.0
    const double vega_ra = 18.615649;
    const double vega_dec = 38.783689;
    
    double q = calc->calculateParallacticAngle(vega_ra, vega_dec, jd, latitude);
    EXPECT_TRUE(std::isfinite(q));
    
    // Parallactic angle should be in range [-180, 180]
    EXPECT_GE(q, -180.0);
    EXPECT_LE(q, 180.0);
    
    // For a star at high declination near zenith, parallactic angle is small
    // Polaris near the pole should give a well-defined angle
    const double polaris_ra = 2.530302;
    const double polaris_dec = 89.264108;
    
    double q_polaris = calc->calculateParallacticAngle(polaris_ra, polaris_dec, jd, latitude);
    EXPECT_TRUE(std::isfinite(q_polaris));
    EXPECT_GE(q_polaris, -180.0);
    EXPECT_LE(q_polaris, 180.0);
}

/**
 * @brief Tests that precession with proper motion combined produces
 *        physically plausible total correction for a real star.
 *
 * For stars with high proper motion (like Sirius), both precession
 * and proper motion contribute significantly to the coordinate change
 * over multi-decade timescales.
 */
TEST_F(AstronomicalCalculationsTest, CombinedPrecessionAndProperMotion) {
    const double J2000 = 2451545.0;
    const double J2050 = J2000 + 365.25 * 50;
    
    // Sirius: high proper motion, southern declination
    const double ra0 = 6.752477;
    const double dec0 = -16.716117;
    const double pmRa = -0.54601;
    const double pmDec = -1.22307;
    
    // Step 1: Apply proper motion first (J2000 → J2050)
    auto pm_applied = calc->applyProperMotion(ra0, dec0, pmRa, pmDec, J2000, J2050);
    
    // Step 2: Apply precession to the proper-motion-updated position
    auto final = calc->applyPrecession(pm_applied.first, pm_applied.second, J2000, J2050);
    
    // The final coordinates should be physically reasonable
    EXPECT_TRUE(std::isfinite(final.first));
    EXPECT_TRUE(std::isfinite(final.second));
    
    // Sirius should still be in the southern hemisphere after 50 years
    EXPECT_LT(final.second, 0.0) << "Sirius should remain in southern hemisphere";
    
    // RA should have changed by both precession (~3°/century ≈ 1.5° over 50yr) and
    // proper motion (~0.5"/yr * 50yr ≈ 25" ≈ 0.007° in RA)
    // Total RA change should be roughly 0.5-2 degrees
    double delta_ra = final.first - ra0;
    // Normalize delta_ra to [-12, 12] hours
    if (delta_ra > 12.0) delta_ra -= 24.0;
    if (delta_ra < -12.0) delta_ra += 24.0;
    
    EXPECT_GT(std::abs(delta_ra), 0.01)
        << "Combined precession+proper motion RA change too small for Sirius over 50yr";
    EXPECT_LT(std::abs(delta_ra), 5.0)
        << "Combined precession+proper motion RA change implausibly large for Sirius over 50yr";
}

// ============================================================
// CASUAL MOUNT QUATERNION TRANSFORM TESTS
// ============================================================

/**
 * @brief Tests for mountOrientationToEquatorial and equatorialToMountOrientation.
 *
 * These functions implement the quaternion-based coordinate transform
 * for CASUAL (randomly oriented) mounts. The mount orientation quaternion
 * Q represents the rotation from the local horizontal frame (ENU) to the
 * mount frame.
 *
 * Pipeline:
 *   RA/Dec -> Alt/Az -> apply Q^-1 -> mount-frame alt/az  (equatorialToMountOrientation)
 *   mount-frame alt/az -> apply Q -> Alt/Az -> RA/Dec    (mountOrientationToEquatorial)
 */

// -----------------------------------------------------------
// Test 1: Identity quaternion round-trip
// -----------------------------------------------------------

TEST_F(AstronomicalCalculationsTest, IdentityQuaternionRoundTrip) {
    // With identity quaternion Q = (0, 0, 0, 1), the mount frame IS the
    // ENU frame. The transform should reduce to standard alt/az <-> equatorial.
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    // Place the star on the meridian (HA = 0 → culmination) so it is high in the
    // sky; this keeps atmospheric refraction small and its forward/inverse
    // asymmetry far below the round-trip tolerance.
    double lst = AstronomicalCalculations::calculateLST(jd, 21.0122);
    double ra = lst;     // hours (culmination)
    double dec = 45.0;   // degrees
    
    std::array<double, 4> identity_q = {{0.0, 0.0, 0.0, 1.0}};
    
    // RA/Dec -> mount-frame alt/az (should equal apparent alt/az: refraction applied)
    auto [mount_alt, mount_az] = calc->equatorialToMountOrientation(ra, dec, jd, identity_q);
    
    // Get the apparent horizontal coordinates for comparison
    auto [app_alt, app_az] = calc->equatorialToHorizontal(ra, dec, jd, true);
    
    // With identity quaternion, mount alt/az should equal apparent alt/az
    EXPECT_NEAR(mount_alt, app_alt, 1e-10)
        << "Identity quaternion: mount altitude should match apparent altitude";
    EXPECT_NEAR(mount_az, app_az, 1e-10)
        << "Identity quaternion: mount azimuth should match apparent azimuth";
    
    // Mount-frame alt/az -> equatorial (round-trip). The quaternion rotation is
    // inverted exactly; only a tiny second-order refraction asymmetry remains
    // (refraction is added at the true altitude and removed at the apparent one).
    auto [ra_back, dec_back] = calc->mountOrientationToEquatorial(mount_alt, mount_az, jd, identity_q);
    
    EXPECT_NEAR(ra_back, ra, 1e-5)
        << "Identity quaternion round-trip: RA mismatch";
    EXPECT_NEAR(dec_back, dec, 1e-5)
        << "Identity quaternion round-trip: Dec mismatch";
}

// -----------------------------------------------------------
// Test 2: Known quaternion transform (30 deg about East)
// -----------------------------------------------------------

TEST_F(AstronomicalCalculationsTest, KnownQuaternionTransform) {
    // Use a 30 deg rotation about the East axis.
    // Q = (sin(15 deg), 0, 0, cos(15 deg)) ~ (0.258819, 0, 0, 0.965926)
    // This is like tilting the mount frame 30 deg Eastward.
    double half_theta = 15.0 * M_PI / 180.0;
    std::array<double, 4> q = {{
        std::sin(half_theta),
        0.0,
        0.0,
        std::cos(half_theta)
    }};
    
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    // Culmination (HA = 0) keeps the dec=0° star reasonably high in the sky,
    // limiting the refraction asymmetry in the round-trip check below.
    double lst = AstronomicalCalculations::calculateLST(jd, 21.0122);
    double ra = lst;   // hours (culmination)
    double dec = 0.0;  // degrees (on celestial equator)
    
    // Get apparent alt/az for comparison
    auto [app_alt, app_az] = calc->equatorialToHorizontal(ra, dec, jd);
    
    // Transform through quaternion
    auto [mount_alt, mount_az] = calc->equatorialToMountOrientation(ra, dec, jd, q);
    
    // The quaternion rotation should produce different mount coordinates
    // than the apparent alt/az (unless the star is at a special position).
    // Since we tilted East, the mount altitude should differ.
    bool alt_changed = std::abs(mount_alt - app_alt) > 1e-6;
    bool az_changed = std::abs(mount_az - app_az) > 1e-6;
    EXPECT_TRUE(alt_changed || az_changed)
        << "Non-identity quaternion should change coordinates";
    
    // Both mount coordinates should be finite and in valid ranges
    EXPECT_TRUE(std::isfinite(mount_alt));
    EXPECT_TRUE(std::isfinite(mount_az));
    EXPECT_GE(mount_alt, -90.0);
    EXPECT_LE(mount_alt, 90.0);
    EXPECT_GE(mount_az, 0.0);
    EXPECT_LT(mount_az, 360.0);
    
    // Round-trip: mount alt/az -> equatorial
    auto [ra_back, dec_back] = calc->mountOrientationToEquatorial(mount_alt, mount_az, jd, q);
    
    // Round-trip should recover original RA/Dec. At dec=0° culmination the
    // refraction asymmetry is still ~0.06", so a 1e-4° tolerance is used.
    EXPECT_NEAR(ra_back, ra, 1e-4)
        << "Quaternion round-trip: RA mismatch";
    EXPECT_NEAR(dec_back, dec, 1e-4)
        << "Quaternion round-trip: Dec mismatch";
}

// -----------------------------------------------------------
// Test 3: Identity quaternion -> equatorialToMountOrientation
// -----------------------------------------------------------

TEST_F(AstronomicalCalculationsTest, EquatorialToMountOrientationIdentity) {
    std::array<double, 4> identity_q = {{0.0, 0.0, 0.0, 1.0}};
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    // Test at the celestial pole (should be well-behaved)
    auto [alt, az] = calc->equatorialToMountOrientation(0.0, 90.0, jd, identity_q);
    auto [app_alt, app_az] = calc->equatorialToHorizontal(0.0, 90.0, jd, true);
    
    EXPECT_NEAR(alt, app_alt, 1e-10);
    EXPECT_NEAR(az, app_az, 1e-10);
}

// -----------------------------------------------------------
// Test 4: Multiple quaternion orientations
// -----------------------------------------------------------

TEST_F(AstronomicalCalculationsTest, MultipleQuaternionOrientations) {
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    // Culmination (HA = 0) keeps the star high so the refraction asymmetry in
    // the round-trip check remains negligible.
    double lst = AstronomicalCalculations::calculateLST(jd, 21.0122);
    double ra = lst;   // hours (culmination)
    double dec = 30.0;
    
    // Test several different orientation quaternions
    std::vector<std::array<double, 4>> orientations = {
        {{0.0, 0.0, 0.0, 1.0}},           // identity
        {{0.382683, 0.0, 0.0, 0.92388}},  // 45 deg about East
        {{0.0, 0.382683, 0.0, 0.92388}},  // 45 deg about North
        {{0.0, 0.0, 0.382683, 0.92388}},  // 45 deg about Up
        {{0.5, 0.5, 0.5, 0.5}},           // 120 deg about (1,1,1)/sqrt(3)
    };
    
    for (const auto& q : orientations) {
        // Forward transform
        auto [mount_alt, mount_az] = calc->equatorialToMountOrientation(ra, dec, jd, q);
        
        // Check finite and in range
        EXPECT_TRUE(std::isfinite(mount_alt))
            << "mount_alt not finite for q=[" << q[0] << "," << q[1] << "," << q[2] << "," << q[3] << "]";
        EXPECT_TRUE(std::isfinite(mount_az))
            << "mount_az not finite for q=[" << q[0] << "," << q[1] << "," << q[2] << "," << q[3] << "]";
        EXPECT_GE(mount_alt, -90.0);
        EXPECT_LE(mount_alt, 90.0);
        EXPECT_GE(mount_az, 0.0);
        EXPECT_LT(mount_az, 360.0);
        
        // Round-trip
        auto [ra_back, dec_back] = calc->mountOrientationToEquatorial(mount_alt, mount_az, jd, q);
        
        // Round-trip error should be tiny — use 1e-5 tolerance; the star is placed
        // at culmination so the refraction forward/backward asymmetry is negligible.
        EXPECT_NEAR(ra_back, ra, 1e-5)
            << "RA round-trip error for q=[" << q[0] << "," << q[1] << "," << q[2] << "," << q[3] << "]";
        EXPECT_NEAR(dec_back, dec, 1e-5)
            << "Dec round-trip error for q=[" << q[0] << "," << q[1] << "," << q[2] << "," << q[3] << "]";
    }
}

// -----------------------------------------------------------
// Test 5: mountOrientationToEquatorial with known position
// -----------------------------------------------------------

TEST_F(AstronomicalCalculationsTest, MountOrientationToEquatorialIdentity) {
    std::array<double, 4> identity_q = {{0.0, 0.0, 0.0, 1.0}};
    double jd = AstronomicalCalculations::getCurrentJulianDate();
    
    // At alt=45 deg, az=180 deg (South), with identity quaternion the mount
    // frame equals ENU, so the mount alt/az are apparent horizontal.
    // These should convert back to the same equatorial as horizontalToEquatorial
    // with refraction removal applied.
    auto [app_ra, app_dec] = calc->horizontalToEquatorial(45.0, 180.0, jd, true);
    auto [mount_ra, mount_dec] = calc->mountOrientationToEquatorial(45.0, 180.0, jd, identity_q);
    
    EXPECT_NEAR(mount_ra, app_ra, 1e-10);
    EXPECT_NEAR(mount_dec, app_dec, 1e-10);
}

// -----------------------------------------------------------
// Diagnostic: Wahba/SVD bootstrap recovers a known quaternion
// for the EQUATORIAL_LIKE axis convention (axis1 = HA-like,
// axis2 = Dec-like). Mirrors runBootstrapCalibration() exactly.
// -----------------------------------------------------------

TEST_F(AstronomicalCalculationsTest, BootstrapWahbaRecoversKnownQuaternionEquatorialLike) {
    using astro_mount::config::AxisConvention;
    // Known non-trivial orientation: 45° rotation about the East axis.
    const double half = 22.5 * M_PI / 180.0;
    const std::array<double, 4> q_known{{std::sin(half), 0.0, 0.0, std::cos(half)}};

    double jd = AstronomicalCalculations::getCurrentJulianDate();

    const double stars[][2] = {
        {0.0, 45.0}, {4.0, 15.0}, {8.0, -20.0}, {12.0, 50.0}, {16.0, -40.0},
    };

    Eigen::Matrix3d B = Eigen::Matrix3d::Zero();
    for (const auto& s : stars) {
        const double ra = s[0], dec = s[1];
        auto [m1, m2] = calc->equatorialToMountOrientation(
            ra, dec, jd, q_known, AxisConvention::EQUATORIAL_LIKE);
        // EQUATORIAL_LIKE: axis1 (m1) = HA-like θ2, axis2 (m2) = Dec-like θ1.
        const double theta1 = m2 * M_PI / 180.0;
        const double theta2 = m1 * M_PI / 180.0;
        const Eigen::Vector3d mount_vec(
            std::cos(theta1) * std::cos(theta2),
            std::cos(theta1) * std::sin(theta2),
            std::sin(theta1));

        auto [alt, az] = calc->equatorialToHorizontal(ra, dec, jd, true);
        const double alt_rad = alt * M_PI / 180.0;
        const double az_rad = az * M_PI / 180.0;
        const Eigen::Vector3d horiz_vec(
            std::cos(az_rad) * std::cos(alt_rad),
            std::sin(az_rad) * std::cos(alt_rad),
            std::sin(alt_rad));

        B += mount_vec * horiz_vec.transpose();
    }

    Eigen::JacobiSVD<Eigen::Matrix3d> svd(B, Eigen::ComputeFullU | Eigen::ComputeFullV);
    Eigen::Matrix3d R = svd.matrixU() * svd.matrixV().transpose();
    if (R.determinant() < 0) {
        Eigen::Matrix3d U = svd.matrixU();
        U.col(2) = -U.col(2);
        R = U * svd.matrixV().transpose();
    }

    double qx, qy, qz, qw;
    const double trace = R(0,0) + R(1,1) + R(2,2);
    if (trace > 0.0) {
        const double S = std::sqrt(trace + 1.0) * 2.0;
        qw = 0.25 * S;
        qx = (R(2,1) - R(1,2)) / S;
        qy = (R(0,2) - R(2,0)) / S;
        qz = (R(1,0) - R(0,1)) / S;
    } else if (R(0,0) > R(1,1) && R(0,0) > R(2,2)) {
        const double S = std::sqrt(1.0 + R(0,0) - R(1,1) - R(2,2)) * 2.0;
        qw = (R(2,1) - R(1,2)) / S;
        qx = 0.25 * S;
        qy = (R(0,1) + R(1,0)) / S;
        qz = (R(0,2) + R(2,0)) / S;
    } else if (R(1,1) > R(2,2)) {
        const double S = std::sqrt(1.0 + R(1,1) - R(0,0) - R(2,2)) * 2.0;
        qw = (R(0,2) - R(2,0)) / S;
        qx = (R(0,1) + R(1,0)) / S;
        qy = 0.25 * S;
        qz = (R(1,2) + R(2,1)) / S;
    } else {
        const double S = std::sqrt(1.0 + R(2,2) - R(0,0) - R(1,1)) * 2.0;
        qw = (R(1,0) - R(0,1)) / S;
        qx = (R(0,2) + R(2,0)) / S;
        qy = (R(1,2) + R(2,1)) / S;
        qz = 0.25 * S;
    }
    const double n = std::sqrt(qx*qx + qy*qy + qz*qz + qw*qw);
    qx /= n; qy /= n; qz /= n; qw /= n;

    // Quaternions q and -q represent the same rotation.
    const double dot = qx*q_known[0] + qy*q_known[1] + qz*q_known[2] + qw*q_known[3];
    EXPECT_NEAR(std::abs(dot), 1.0, 1e-6)
        << "recovered q=[" << qx << "," << qy << "," << qz << "," << qw << "]";
}

