#ifndef CONFIGURATION_H
#define CONFIGURATION_H

#include <array>
#include <string>
#include <memory>
#include <map>
#include <vector>
#include <nlohmann/json.hpp>
#include "hal/hal_config.h"

namespace astro_mount {
namespace config {

/**
 * @brief Configuration management system
 * 
 * Handles loading, saving, and validation of JSON configuration files.
 */
class Configuration {
public:
    struct LoggingConfig {
        std::string level;
        std::string directory;
        bool console_output;
        int rotation_days{7};
        int max_file_size_mb{10};
    };

    struct NetworkConfig {
        std::string grpc_address;
        int grpc_port;
        int max_connections;
        bool enable_ssl;
        std::string ssl_cert_path;
        std::string ssl_key_path;
    };

    struct AxisPhysicalParameters {
        // Axis scaling factors (per-axis)
        double position_counts_per_degree;  // counts per degree
        double velocity_counts_per_deg_s;   // counts per °/s

        // Encoder parameters
        double encoder_resolution;       // Encoder resolution [counts/rev]
        double encoder_counts_per_arcsec; // Counts per arcsecond
        double encoder_quantization_error; // Quantization error [arcseconds]
        
        // Gear parameters
        double gear_ratio;               // Total gear ratio (motor:output)
        double worm_ratio;               // Worm gear ratio (if applicable)
        int worm_teeth;                  // Number of worm teeth
        int worm_wheel_teeth;            // Number of worm wheel teeth
        
        // Cyclic errors (periodic errors)
        double cyclic_error_amplitude;   // Amplitude of cyclic error [arcseconds]
        double cyclic_error_period;      // Period of cyclic error [degrees]
        std::array<double, 8> cyclic_harmonics; // Harmonic coefficients for cyclic error
        
        // Backlash parameters
        double backlash;                 // Backlash [arcseconds]
        double backlash_temp_coeff;      // Backlash temperature coefficient [arcseconds/°C]
        
        // Stiffness and compliance
        double axis_stiffness;           // Axis stiffness [arcseconds/Nm]
        double torsional_compliance;     // Torsional compliance [rad/Nm]
        
        // Temperature coefficients
        double expansion_coeff;          // Thermal expansion coefficient [1/°C]
        double temp_gear_error_coeff;    // Gear error temperature coefficient [arcseconds/°C]
        
        // Calibration data
        std::vector<double> calibration_table; // Calibration table [counts → arcseconds]
        double calibration_temp;         // Temperature during calibration [°C]
    };

    struct MountConfig {
        std::string type;
        // Axis role convention for CASUAL mounts ("altaz" | "equatorial").
        std::string axis_convention{"altaz"};
        double latitude;
        double longitude;
        double altitude;
        // DUT1 = UT1 - UTC [s], |DUT1| <= 0.9 s (IERS Bulletin A).
        double dut1_seconds{0.0};
        double max_slew_rate;
        // Mount physical parameters (TPOINT model — R5)
        double mount_height{0.0};   // Pier/tripod height above ground [m]
        double pier_west{0.0};      // West pier indicator/height (0 = inactive)
        double pier_east{0.0};      // East pier indicator/height (0 = inactive)
        double max_tracking_rate;
        double slew_acceleration;
        double tracking_acceleration;
        
        double default_temperature;
        double default_pressure;
        double default_humidity;
        bool use_encoders;
        bool encoders_absolute;
        double encoder_resolution;
        
        // Position/rate tolerance
        double position_tolerance{0.1};
        double rate_tolerance{0.01};
        // Post-slew verification tolerance (servo degrees).
        double slew_verify_tolerance_servo_deg{10.0};
        
        // Meridian flip configuration
        bool meridian_flip_enabled{true};
        // Enable the one-shot meridian-crossing trigger.  Default false: the
        // automatic flip is driven only by the winding-based trigger.
        bool meridian_flip_meridian_trigger_enabled{false};
        double meridian_flip_delay_minutes{5.0};
        double meridian_flip_hysteresis_degrees{0.5};
        double meridian_flip_timeout_seconds{120.0};
        /// Declination threshold for the automatic meridian flip [degrees].
        /// Targets with |Dec| above this value (near the celestial pole) must
        /// NOT trigger a flip: the hour angle is degenerate there and a flip
        /// degenerates into a meaningless ~180° HA swing (e.g. Polaris, Dec≈89°).
        double meridian_flip_max_dec_deg{85.0};
        // Maximum acceptable accumulated winding from Home per axis [degrees].
        // axis1 (HA) is the automatic-flip trigger when |winding| >= this value;
        // axis2 (Dec) bounds the winding of computed flip targets.
        double max_winding_axis1_degrees{180.0};
        double max_winding_axis2_degrees{180.0};
        // What the Dec axis must read on the OTHER pier side for the same sky
        // declination (selected after the on-hardware verification test):
        //   "unchanged"  - axis2 == sky Dec on both sides
        //                  (pier-agnostic / non-German-equatorial Dec axis)
        //   "negate"     - axis2 == -sky Dec on the other side
        //                  (classic German equatorial, Dec measured from equator)
        //   "complement" - axis2 == 180° - sky Dec
        //                  (Dec measured from the celestial pole; use with
        //                   soft_limit_axis2_min/max covering e.g. [-5, 185])
        std::string meridian_flip_dec_mode{"unchanged"};
        
        // Soft limits
        bool soft_limits_enabled{true};
        double soft_limit_axis1_min{-270.0};
        double soft_limit_axis1_max{270.0};
        double soft_limit_axis2_min{-5.0};
        double soft_limit_axis2_max{185.0};
        double soft_limit_warning_degrees{10.0};
        double soft_limit_deceleration_degrees{5.0};
        double soft_limit_tracking_rate_factor{0.1};
        
        // Park position
        double park_position_axis1{0.0};
        double park_position_axis2{90.0};
        
        // Atmospheric refraction correction
        bool enable_refraction_correction{true};
        
        // Equatorial tracking mode: false = Profile Position (default, stable),
        // true = Profile Velocity (experimental)
        bool equatorial_tracking_velocity_mode{false};

        // Tracking command mode selector:
        //   "auto"     — Profile Position for every mount type (default)
        //   "position" — Profile Position for every mount type
        //   "velocity" — Profile Velocity for every mount type
        std::string tracking_mode{"auto"};

        // Auto-track after a normal Goto (SlewToCoordinates) completes.
        // When true, the controller starts sidereal tracking of the Goto target
        // once the slew settles. Runtime-modifiable via UpdateConfiguration.
        bool auto_track_after_goto{true};

        // Continue-on-error policy (see config::MountConfig::ignore_errors).
        bool ignore_errors{true};

        // Tracking/guiding CSV telemetry logger.
        bool tracking_log_enabled{false};
        std::string tracking_log_directory{"/var/log/astro-mount/tracking"};
        int tracking_log_interval_ms{500};

        // In-memory status/velocity history used by the web UI chart.
        // The controller samples its status at the configured interval and
        // retains the last N minutes of actual axis rates.
        int velocity_history_duration_minutes{10};
        int velocity_history_sample_interval_ms{1000};

        // Position-mode tracking tuning:
        //   tracking_pos_velocity_factor — profile velocity multiplier over the
        //     sidereal servo rate (1.0 = exact sidereal, continuous motion;
        //     1.5 = legacy catch-up behaviour producing stop-start motion).
        //   tracking_pos_lead_seconds — fixed target lead [s] for position-mode
        //     target updates (absorbs loop jitter without a large pointing offset).
        //   tracking_pos_max_lead_seconds — upper bound for the self-tuned lead.
        //     Must be greater than tracking_pos_lead_seconds, otherwise the
        //     adaptive lead has no range and stays fixed at the configured value.
        //   tracking_pos_velocity_margin — bounded scaling factor applied to the
        //     actual tracking rate in position-mode tracking (clamped to
        //     max_tracking_rate).
        double tracking_pos_velocity_factor{1.0};
        double tracking_pos_lead_seconds{0.5};
        double tracking_pos_max_lead_seconds{2.0};
        double tracking_pos_velocity_margin{1.0};
        // Corrective catch-up profile bounds (see mount_config.h).
        double tracking_catchup_velocity_factor{20.0};
        double tracking_catchup_acceleration{500.0};
        // Position-mode target update cadence [Hz] (EQUATORIAL position mode).
        int tracking_pos_update_hz{10};
        int tracking_error_retries{3};

        // Per-axis rotation direction inversion.
        // When true, the motor target position/velocity for this axis is negated.
        bool invert_axis1{false};
        bool invert_axis2{false};
        
        // Loop timing
        int controller_poll_ms{50};
        int tracking_update_ms{20};

        // ── Split tracking loop + PDO fast path ───────────────────────────
        int calc_update_hz{50};
        int io_update_hz{200};
        int telemetry_decimation{5};
        int safety_check_decimation{1};
        bool split_tracking_loop{true};
        bool io_realtime{true};
        int io_realtime_priority{40};
        bool pdo_fast_path{true};
        bool pdo_velocity_mapping{false};
        bool sdo_slow_control{true};
        
        // Mount orientation quaternion (for CASUAL mount type).
        // R4: identity default [qx,qy,qz,qw] = [0,0,0,1] — consistent with
        // MountConfig::MountOrientation (previously 1,0,0,0 = 180° about x).
        std::array<double, 4> orientation_quaternion{0.0, 0.0, 0.0, 1.0};  // [qx, qy, qz, qw]
        
        // Axis physical parameters
        AxisPhysicalParameters ha_axis_params;
        AxisPhysicalParameters dec_axis_params;
    };

    struct TelescopeConfig {
        double focal_length;
        double aperture;
        double tube_length;
        std::string camera_model;
        double pixel_size;
        int sensor_width;
        int sensor_height;

        // LX200 serial interface
        bool lx200_enabled{false};
        std::string lx200_port{"/dev/ttyUSB0"};
        int lx200_baud_rate{9600};
    };

    struct GuiderConfig {
        bool enabled;
        std::string connection_string;
        double max_correction;
        double aggression;
        double guide_rate_arcsec_per_sec;  // Guide pulse rate [arcsec/s], default 0.5× sidereal
        int exposure_time_ms;
        int binning;
    };

    struct KalmanConfig {
        double process_noise;
        double measurement_noise;
        bool adaptive_q;
        bool adaptive_r;
        double innovation_threshold;
        int max_iterations;
    };

    struct TPointConfig {
        uint32_t enabled_terms;
        int min_measurements;
        double max_residual;
        bool auto_calibrate;
    };

    struct CalibrationConfig {
        /// After each auto-bootstrap slew the mount starts tracking the target.
        bool auto_track_after_slew{false};
        /// After the bootstrap/TPOINT calibration finishes the mount starts
        /// tracking the last measured target.
        bool auto_track_after_calibration{false};
    };

    struct FieldRotationParams {
        bool enabled;
        double latitude;
        double altitude;
        double azimuth;
        double computed_rate;
        double applied_correction;
        double temperature;
        double flexure_correction;
    };

    /**
     * @brief External service integration configuration
     *
     * Controls whether the mount controller hosts the dome, derotator and
     * focuser services in-process (all served on the unified gRPC port 50051).
     * Weather, power and sequencer remain separate external gRPC processes.
     * All integrations are disabled by default.
     */
    struct ExternalIntegrationConfig {
        bool dome_enabled{false};
        int dome_update_interval_ms{1000};

        bool derotator_enabled{false};
        int derotator_update_interval_ms{1000};

        bool weather_enabled{false};
        std::string weather_address{"127.0.0.1:50055"};
        int weather_poll_interval_ms{10000};

        // Standalone GPS receiver service (independent of weather).
        bool gps_enabled{false};
        std::string gps_address{"127.0.0.1:50059"};
        int gps_poll_interval_ms{10000};

        bool power_enabled{false};
        std::string power_address{"127.0.0.1:50056"};
        int power_poll_interval_ms{10000};

        bool sequencer_enabled{false};
        std::string sequencer_address{"127.0.0.1:50057"};
        int sequencer_poll_interval_ms{5000};

        bool focuser_enabled{false};
        int focuser_poll_interval_ms{5000};

        // In-process subsystem services added in Phase 2 (P2).
        bool st4_guider_enabled{false};
        bool pec_enabled{false};
    };

    // Forward declaration for HAL configuration (defined in hal/hal_config.h)
    // Use astro_mount::hal::HALConfig directly

    Configuration();
    Configuration(const Configuration& other);
    Configuration(Configuration&& other) noexcept;
    ~Configuration();

    Configuration& operator=(const Configuration& other);
    Configuration& operator=(Configuration&& other) noexcept;

    /**
     * @brief Load configuration from file
     * @param filename Configuration file path
     * @return True if load successful
     */
    bool loadFromFile(const std::string& filename);

    /**
     * @brief Save configuration to file
     * @param filename Configuration file path
     * @return True if save successful
     */
    bool saveToFile(const std::string& filename) const;

    /**
     * @brief Load configuration from JSON string
     * @param json_str JSON configuration string
     * @return True if load successful
     */
    bool loadFromString(const std::string& json_str);

    /**
     * @brief Get configuration as JSON string
     * @return JSON configuration string
     */
    std::string toString() const;

    /**
     * @brief Validate configuration
     * @return Vector of validation errors (empty if valid)
     */
    std::vector<std::string> validate() const;

    /**
     * @brief Get logging configuration
     * @return Logging configuration
     */
    LoggingConfig getLoggingConfig() const;

    /**
     * @brief Get network configuration
     * @return Network configuration
     */
    NetworkConfig getNetworkConfig() const;
    /**
     * @brief Get mount configuration
     * @return Mount configuration
     */
    MountConfig getMountConfig() const;

    /**
     * @brief Get mount orientation quaternion
     * @return Array of 4 doubles [qx, qy, qz, qw]
     */
    std::array<double, 4> getMountOrientationQuaternion() const;

    /**
     * @brief Get telescope configuration
     * @return Telescope configuration
     */
    TelescopeConfig getTelescopeConfig() const;

    /**
     * @brief Get guider configuration
     * @return Guider configuration
     */
    GuiderConfig getGuiderConfig() const;

    /**
     * @brief Get Kalman filter configuration
     * @return Kalman filter configuration
     */
    KalmanConfig getKalmanConfig() const;

    /**
     * @brief Get TPOINT configuration
     * @return TPOINT configuration
     */
    TPointConfig getTPointConfig() const;

    /**
     * @brief Get external service integration configuration
     * @return External integration configuration
     */
    ExternalIntegrationConfig getExternalIntegrationConfig() const;

    /**
     * @brief Get field rotation parameters
     * @return Field rotation parameters
     */
    FieldRotationParams getFieldRotationParams() const;

    /**
     * @brief Set logging configuration
     * @param config Logging configuration
     */
    void setLoggingConfig(const LoggingConfig& config);

    /**
     * @brief Set network configuration
     * @param config Network configuration
     */
    void setNetworkConfig(const NetworkConfig& config);
    /**
     * @brief Set mount configuration
     * @param config Mount configuration
     */
    void setMountConfig(const MountConfig& config);

    /**
     * @brief Set telescope configuration
     * @param config Telescope configuration
     */
    void setTelescopeConfig(const TelescopeConfig& config);

    /**
     * @brief Set guider configuration
     * @param config Guider configuration
     */
    void setGuiderConfig(const GuiderConfig& config);

    /**
     * @brief Set Kalman filter configuration
     * @param config Kalman filter configuration
     */
    void setKalmanConfig(const KalmanConfig& config);

    /**
     * @brief Set TPOINT configuration
     * @param config TPOINT configuration
     */
    void setTPointConfig(const TPointConfig& config);

    /**
     * @brief Get calibration (auto-bootstrap) configuration
     * @return Calibration configuration
     */
    CalibrationConfig getCalibrationConfig() const;

    /**
     * @brief Set calibration (auto-bootstrap) configuration
     * @param config Calibration configuration
     */
    void setCalibrationConfig(const CalibrationConfig& config);

    /**
     * @brief Set field rotation parameters
     * @param config Field rotation parameters
     */
    void setFieldRotationParams(const FieldRotationParams& config);

    /**
     * @brief Get HAL configuration
     * @return HAL configuration
     */
    astro_mount::hal::HALConfig getHALConfig() const;

    /**
     * @brief Set HAL configuration
     * @param config HAL configuration
     */
    void setHALConfig(const astro_mount::hal::HALConfig& config);

    /**
     * @brief Get default configuration
     * @return Default configuration
     */
    static Configuration getDefault();

    /**
     * @brief Merge with another configuration
     * @param other Configuration to merge with
     * @param overwrite True to overwrite existing values
     */
    void merge(const Configuration& other, bool overwrite = true);

    /**
     * @brief Get configuration value by path
     * @param path JSON path (e.g., "logging.level")
     * @return Value as string
     */
    std::string getValue(const std::string& path) const;

    /**
     * @brief Set configuration value by path
     * @param path JSON path (e.g., "logging.level")
     * @param value Value to set
     * @return True if set successful
     */
    bool setValue(const std::string& path, const std::string& value);

    /**
     * @brief Check if configuration has been modified
     * @return True if modified since load
     */
    bool isModified() const;

    /**
     * @brief Reset modification flag
     */
    void resetModified();

private:
    class Impl;
    std::unique_ptr<Impl> pimpl;
};

} // namespace config
} // namespace astro_mount

#endif // CONFIGURATION_H