#include "logging/tracking_csv_logger.h"

#include "logging/logger.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <sstream>

namespace astro_mount {
namespace logging {

namespace {
constexpr const char* kCsvHeader =
    "timestamp,tracking,guiding,slewing,object,"
    "mount_ra_hours,mount_dec_deg,"
    "telescope_axis1_deg,telescope_axis2_deg,"
    "servo_axis1_deg,servo_axis2_deg,"
    "target_ra_hours,target_dec_deg,"
    "commanded_rate_axis1_dps,commanded_rate_axis2_dps,"
    "actual_rate_axis1_dps,actual_rate_axis2_dps,"
    "tracking_error_ra_arcsec,tracking_error_dec_arcsec\n";
} // namespace

TrackingCsvLogger::TrackingCsvLogger() = default;

TrackingCsvLogger::~TrackingCsvLogger() {
    stop();
}

void TrackingCsvLogger::configure(bool enabled,
                                  const std::string& directory,
                                  int interval_ms) {
    bool need_start = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        directory_ = directory.empty() ? std::string("/var/log/astro-mount/tracking") : directory;
        interval_ms_ = std::max(50, interval_ms);
        enabled_.store(enabled, std::memory_order_relaxed);
        if (!enabled) {
            closeFileLocked();
        }
        // Start the worker lazily on the first enable so the mechanism is
        // completely inactive (no thread) while disabled by default.
        need_start = enabled && static_cast<bool>(provider_);
    }
    if (need_start && !running_.exchange(true, std::memory_order_relaxed)) {
        thread_ = std::thread(&TrackingCsvLogger::loop, this);
    }
}

void TrackingCsvLogger::start(SampleProvider provider) {
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        provider_ = std::move(provider);
        enabled = enabled_.load(std::memory_order_relaxed);
    }
    // The logger is disabled by default: store the provider but do not spawn
    // the worker thread until tracking_log_enabled becomes true.
    if (enabled && !running_.exchange(true, std::memory_order_relaxed)) {
        thread_ = std::thread(&TrackingCsvLogger::loop, this);
    }
}

void TrackingCsvLogger::stop() {
    if (!running_.exchange(false, std::memory_order_relaxed)) {
        if (thread_.joinable()) {
            thread_.join();
        }
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    closeFileLocked();
}

bool TrackingCsvLogger::isEnabled() const {
    return enabled_.load(std::memory_order_relaxed);
}

bool TrackingCsvLogger::isLogging() const {
    return logging_.load(std::memory_order_relaxed);
}

std::string TrackingCsvLogger::currentFilePath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return file_path_;
}

void TrackingCsvLogger::loop() {
    while (running_.load(std::memory_order_relaxed)) {
        int interval = 500;
        bool enabled = false;
        SampleProvider provider;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            interval = interval_ms_;
            enabled = enabled_.load(std::memory_order_relaxed);
            provider = provider_;
        }

        if (enabled && provider) {
            try {
                processSample(provider());
            } catch (const std::exception& e) {
                MOUNT_LOG_WARN("TrackingCsvLogger sample failed: {}", e.what());
            }
        } else {
            std::lock_guard<std::mutex> lock(mutex_);
            closeFileLocked();
        }

        // Sleep in short slices so stop() is responsive.
        const int slice_ms = 50;
        int slept = 0;
        while (slept < interval && running_.load(std::memory_order_relaxed)) {
            const int step = std::min(slice_ms, interval - slept);
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
            slept += step;
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    closeFileLocked();
}

void TrackingCsvLogger::processSample(const TrackingCsvSample& sample) {
    // Log during tracking, guiding, or an active slew/park/flip.  Without the
    // slewing case a position log captured nothing while the mount was moving
    // to a target, so slew speed/position could not be diagnosed from CSV.
    if (!sample.tracking && !sample.guiding && !sample.slewing) {
        std::lock_guard<std::mutex> lock(mutex_);
        closeFileLocked();
        return;
    }

    const std::string timestamp = iso8601Now();

    std::string key = sample.object_key;
    std::string name = sample.object_name;
    if (key.empty()) {
        if (sample.slewing && !sample.tracking && !sample.guiding) {
            key = "slew";
            if (name.empty()) name = "slew";
        } else {
            std::ostringstream oss;
            oss << (sample.tracking ? "tracking" : "guiding");
            oss << "_ra" << std::fixed << std::setprecision(5) << sample.target_ra_hours
                << "_dec" << std::fixed << std::setprecision(4) << sample.target_dec_deg;
            key = oss.str();
            if (name.empty()) {
                name = key;
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!file_.is_open() || key != current_object_key_) {
        closeFileLocked();
        if (!openFileLocked(key, name, timestamp)) {
            return;
        }
    }

    file_ << timestamp << ','
          << (sample.tracking ? 1 : 0) << ','
          << (sample.guiding ? 1 : 0) << ','
          << (sample.slewing ? 1 : 0) << ','
          << name << ','
          << std::fixed
          << std::setprecision(6) << sample.mount_ra_hours << ','
          << std::setprecision(6) << sample.mount_dec_deg << ','
          << std::setprecision(6) << sample.telescope_axis1_deg << ','
          << std::setprecision(6) << sample.telescope_axis2_deg << ','
          << std::setprecision(6) << sample.servo_axis1_deg << ','
          << std::setprecision(6) << sample.servo_axis2_deg << ','
          << std::setprecision(6) << sample.target_ra_hours << ','
          << std::setprecision(6) << sample.target_dec_deg << ','
          << std::setprecision(6) << sample.commanded_rate_axis1_dps << ','
          << std::setprecision(6) << sample.commanded_rate_axis2_dps << ','
          << std::setprecision(6) << sample.actual_rate_axis1_dps << ','
          << std::setprecision(6) << sample.actual_rate_axis2_dps << ','
          << std::setprecision(3) << sample.tracking_error_ra_arcsec << ','
          << std::setprecision(3) << sample.tracking_error_dec_arcsec << '\n';
    file_.flush();
    logging_.store(true, std::memory_order_relaxed);
}

bool TrackingCsvLogger::openFileLocked(const std::string& object_key,
                                       const std::string& object_name,
                                       const std::string& timestamp) {
    std::error_code ec;
    std::filesystem::create_directories(directory_, ec);
    if (ec) {
        MOUNT_LOG_ERROR("TrackingCsvLogger: cannot create directory '{}': {}",
                        directory_, ec.message());
        return false;
    }

    // Timestamp is ISO-8601; make it filename-safe (2026-11-30T21:30:00Z →
    // 20261130_213000Z).
    std::string ts = timestamp;
    ts.erase(std::remove(ts.begin(), ts.end(), '-'), ts.end());
    ts.erase(std::remove(ts.begin(), ts.end(), ':'), ts.end());
    std::replace(ts.begin(), ts.end(), 'T', '_');

    std::string base = sanitizeComponent(object_key.empty() ? object_name : object_key);
    if (base.empty()) {
        base = "object";
    }

    std::filesystem::path path = std::filesystem::path(directory_) /
        ("tracking_" + base + "_" + ts + ".csv");

    file_.open(path.string(), std::ios::out | std::ios::trunc);
    if (!file_.is_open()) {
        MOUNT_LOG_ERROR("TrackingCsvLogger: cannot open '{}'", path.string());
        return false;
    }

    file_ << kCsvHeader;
    file_.flush();
    current_object_key_ = object_key;
    file_path_ = path.string();
    MOUNT_LOG_INFO("TrackingCsvLogger: logging to '{}'", file_path_);
    return true;
}

void TrackingCsvLogger::closeFileLocked() {
    if (file_.is_open()) {
        file_.flush();
        file_.close();
        MOUNT_LOG_INFO("TrackingCsvLogger: closed '{}'", file_path_);
    }
    current_object_key_.clear();
    logging_.store(false, std::memory_order_relaxed);
}

std::string TrackingCsvLogger::sanitizeComponent(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else if (std::isspace(c) || c == '/' || c == '\\' || c == ':') {
            out.push_back('_');
        }
    }
    // Collapse repeated underscores and trim.
    std::string compact;
    compact.reserve(out.size());
    for (char c : out) {
        if (c == '_' && !compact.empty() && compact.back() == '_') {
            continue;
        }
        compact.push_back(c);
    }
    while (!compact.empty() && compact.front() == '_') compact.erase(compact.begin());
    while (!compact.empty() && compact.back() == '_') compact.pop_back();
    return compact;
}

std::string TrackingCsvLogger::iso8601Now() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

} // namespace logging
} // namespace astro_mount
