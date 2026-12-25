#ifndef SAFETY_CONFIG_H
#define SAFETY_CONFIG_H

#include <string>

namespace astro_mount {
namespace config {

/**
 * @brief Safety-related configuration — soft limits, meridian flip, park, refraction
 *
 * Contains all parameters that define the mount's safety behaviour,
 * including motion limits, automatic meridian flip logic, park position,
 * and atmospheric correction settings.
 */
struct SafetyConfig {
    // Soft limits
    bool soft_limits_enabled{true};
    double soft_limit_axis1_min{-270.0};
    double soft_limit_axis1_max{270.0};
    double soft_limit_axis2_min{-5.0};
    double soft_limit_axis2_max{185.0};
    double soft_limit_warning_degrees{10.0};       ///< Distance from hard limit to start warning [degrees]
    double soft_limit_deceleration_degrees{5.0};   ///< Distance from hard limit to start deceleration [degrees]
    double soft_limit_tracking_rate_factor{0.1};    ///< Minimum tracking rate factor at hard limit (0..1)
    
    // Meridian flip configuration
    bool meridian_flip_enabled{true};
    /// Enable the one-shot meridian-crossing trigger (folded HA > hysteresis
    /// before the first flip of a session).  Disabled by default: the automatic
    /// flip is driven solely by the winding-based trigger below.  Set true to
    /// additionally flip immediately at the first meridian crossing.
    bool meridian_flip_meridian_trigger_enabled{false};
    double meridian_flip_delay_minutes{5.0};
    double meridian_flip_hysteresis_degrees{0.5};
    double meridian_flip_timeout_seconds{120.0};  ///< Max time for flip slew before ERROR state
    /// Declination threshold for the automatic meridian flip [degrees].
    /// Targets with |Dec| above this value (near the celestial pole) must not
    /// trigger a flip — the hour angle is degenerate there.
    double meridian_flip_max_dec_deg{85.0};
    /// Maximum acceptable accumulated winding (rotation from Home) of axis1
    /// [degrees].  During equatorial tracking the automatic flip is armed as
    /// soon as |winding| >= this value (in addition to the meridian-crossing
    /// trigger), so the HA axis never winds into the soft-limit stop during a
    /// long session.  For a 180° flip to keep the winding bounded, this should
    /// be >= 90°; the flip target is rejected when its resulting winding would
    /// exceed the limit.
    double max_winding_axis1_degrees{180.0};
    /// Maximum acceptable accumulated winding (rotation from Home) of axis2
    /// [degrees].  Flip targets whose axis2 winding would exceed this value are
    /// rejected.
    double max_winding_axis2_degrees{180.0};
    /// What the Dec axis must read on the OTHER pier side for the same sky
    /// declination — selected after the on-hardware verification test:
    ///   "unchanged"  axis2 == sky Dec on both sides (pier-agnostic Dec axis)
    ///   "negate"     axis2 == -sky Dec (classic German equatorial)
    ///   "complement" axis2 == 180° - sky Dec (Dec measured from the pole;
    ///                pair with soft limits covering e.g. [-5, 185])
    std::string meridian_flip_dec_mode{"unchanged"};
    
    // Park position (configurable, e.g. NCP for equatorial: HA=0°, Dec=90°)
    double park_position_axis1{0.0};   ///< Park target for axis 1 (HA) [degrees]
    double park_position_axis2{90.0};  ///< Park target for axis 2 (Dec) [degrees] — NCP default
    
    // Atmospheric refraction correction
    bool enable_refraction_correction{true};  ///< Apply real-time refraction correction in tracking loop
};

} // namespace config
} // namespace astro_mount

#endif // SAFETY_CONFIG_H
