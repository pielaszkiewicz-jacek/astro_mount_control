#ifndef TRACKING_CSV_LOGGER_H
#define TRACKING_CSV_LOGGER_H

#include <atomic>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace astro_mount {
namespace logging {

/**
 * @brief One telemetry sample written to the tracking CSV log.
 *
 * Coordinates use the same units as MountController::MountStatus:
 * RA in hours, Dec and axis positions in degrees, rates in deg/s,
 * tracking errors in arcseconds.
 */
struct TrackingCsvSample {
    bool tracking{false};
    bool guiding{false};
    /// True while the mount is executing a slew / park / meridian flip.  Lets
    /// the logger capture the actual axis motion outside tracking sessions.
    bool slewing{false};

    double mount_ra_hours{0.0};
    double mount_dec_deg{0.0};

    double telescope_axis1_deg{0.0};
    double telescope_axis2_deg{0.0};
    double servo_axis1_deg{0.0};
    double servo_axis2_deg{0.0};

    double target_ra_hours{0.0};
    double target_dec_deg{0.0};

    double commanded_rate_axis1_dps{0.0};
    double commanded_rate_axis2_dps{0.0};
    double actual_rate_axis1_dps{0.0};
    double actual_rate_axis2_dps{0.0};

    double tracking_error_ra_arcsec{0.0};
    double tracking_error_dec_arcsec{0.0};

    /// Stable identity of the currently tracked/guided object. A change of
    /// this key rotates the CSV file.
    std::string object_key;
    /// Human-readable object name stored in the CSV row.
    std::string object_name;
};

/**
 * @brief Periodic CSV logger for mount tracking / guiding telemetry.
 *
 * The logger owns a background thread that polls a sample provider. Samples
 * are written only while tracking or guiding is active. A new CSV file is
 * created whenever the object key changes, and the file is closed when both
 * tracking and guiding stop.
 */
class TrackingCsvLogger {
public:
    using SampleProvider = std::function<TrackingCsvSample()>;

    TrackingCsvLogger();
    ~TrackingCsvLogger();

    TrackingCsvLogger(const TrackingCsvLogger&) = delete;
    TrackingCsvLogger& operator=(const TrackingCsvLogger&) = delete;

    /**
     * @brief Update runtime configuration.
     * @param enabled    Enable/disable writing samples
     * @param directory  Output directory (created if missing)
     * @param interval_ms Sampling interval in milliseconds
     */
    void configure(bool enabled, const std::string& directory, int interval_ms);

    /// Start the background polling thread (no-op if already running).
    void start(SampleProvider provider);

    /// Stop the background thread and close any open file.
    void stop();

    bool isEnabled() const;
    bool isLogging() const;
    std::string currentFilePath() const;

private:
    void loop();
    void processSample(const TrackingCsvSample& sample);
    bool openFileLocked(const std::string& object_key,
                        const std::string& object_name,
                        const std::string& timestamp);
    void closeFileLocked();
    static std::string sanitizeComponent(const std::string& value);
    static std::string iso8601Now();

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> logging_{false};
    std::string directory_;
    std::string file_path_;
    int interval_ms_{500};

    std::thread thread_;
    SampleProvider provider_;

    std::ofstream file_;
    std::string current_object_key_;
};

} // namespace logging
} // namespace astro_mount

#endif // TRACKING_CSV_LOGGER_H
