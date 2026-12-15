#include "gps/include/gps_service_impl.h"
#include "config/service_config_manager.h"
#include "weather/sensors/gps_receiver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <thread>
#include <nlohmann/json.hpp>
#include <google/protobuf/util/time_util.h>

namespace astro_gps {

using astro_mount::weather::GpsReceiver;
using astro_mount::weather::NmeaGpsReceiver;
using astro_mount::weather::SimulatedGpsReceiver;

namespace {

/**
 * Build a receiver from the parsed JSON configuration.
 *
 * @param enabledOut   Receives the configured "enabled" flag.
 * @param pollOut      Receives the (clamped) subscription poll interval.
 * @param warningOut   Optional warning when the receiver is configured but
 *                     hardware initialisation failed.
 * @return false on validation errors (receiver is not modified).
 */
bool buildReceiver(const nlohmann::json& cfg,
                   std::unique_ptr<GpsReceiver>& receiverOut,
                   bool& enabledOut,
                   int& pollOut,
                   std::string& messageOut,
                   std::string& errorOut) {
    receiverOut.reset();
    enabledOut = cfg.value("enabled", false);
    pollOut = std::clamp(cfg.value("poll_interval_seconds", 1), 1, 60);

    if (!enabledOut) {
        return true;
    }

    const std::string driver = cfg.value("driver", "simulated");
    std::unique_ptr<GpsReceiver> receiver;

    if (driver == "nmea") {
        const std::string device = cfg.value("device", "/dev/ttyUSB0");
        const int baud = cfg.value("baud_rate", 9600);
        if (device.empty()) {
            errorOut = "GPS device path must not be empty for the 'nmea' driver";
            return false;
        }
        if (baud <= 0) {
            errorOut = "GPS baud_rate must be > 0";
            return false;
        }
        receiver = std::make_unique<NmeaGpsReceiver>(device, baud);
    } else if (driver == "simulated") {
        const double lat = cfg.value("latitude", 52.0);
        const double lon = cfg.value("longitude", 21.0);
        const double alt = cfg.value("altitude_m", 100.0);
        if (!std::isfinite(lat) || lat < -90.0 || lat > 90.0) {
            errorOut = "GPS latitude must be within [-90, 90]";
            return false;
        }
        if (!std::isfinite(lon) || lon < -180.0 || lon > 180.0) {
            errorOut = "GPS longitude must be within [-180, 180]";
            return false;
        }
        receiver = std::make_unique<SimulatedGpsReceiver>(lat, lon, alt);
    } else {
        errorOut = "Unknown GPS driver '" + driver + "' (expected 'nmea' or 'simulated')";
        return false;
    }

    if (!receiver->initialize()) {
        std::cerr << "[GpsServiceImpl] GPS receiver '" << receiver->name()
                  << "' failed to initialise — no GPS receiver attached\n";
        messageOut = "Receiver failed to initialise; service running without a fix";
        receiverOut.reset();
        return true;
    }

    receiverOut = std::move(receiver);
    return true;
}

} // namespace

GpsServiceImpl::GpsServiceImpl(const std::string& config_path)
    : config_path_(config_path) {
    std::ifstream file(config_path_);
    if (!file.is_open()) {
        std::cerr << "[GpsServiceImpl] Cannot open config: " << config_path_
                  << " — running without a GPS receiver\n";
        return;
    }
    try {
        nlohmann::json cfg;
        file >> cfg;
        if (!cfg.is_object()) {
            std::cerr << "[GpsServiceImpl] Config is not a JSON object\n";
            return;
        }
        std::string message, error;
        std::unique_ptr<GpsReceiver> receiver;
        bool enabled = false;
        int poll_interval = 1;
        if (!buildReceiver(cfg, receiver, enabled, poll_interval, message, error)) {
            std::cerr << "[GpsServiceImpl] Invalid config: " << error << "\n";
            return;
        }
        enabled_ = enabled;
        poll_interval_seconds_ = poll_interval;
        receiver_ = std::move(receiver);
        std::cerr << "[GpsServiceImpl] Receiver: "
                  << (receiver_ ? receiver_->name() : "disabled")
                  << " (config " << config_path_ << ")\n";
    } catch (const std::exception& e) {
        std::cerr << "[GpsServiceImpl] Config error: " << e.what() << "\n";
    }
}

GpsServiceImpl::~GpsServiceImpl() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (receiver_) receiver_->shutdown();
}

astro_mount::GpsPosition GpsServiceImpl::currentPosition() const {
    astro_mount::GpsPosition pos;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!receiver_) {
        pos.set_fix_valid(false);
        return pos;
    }

    auto data = receiver_->readPosition();
    pos.set_latitude(data.latitude);
    pos.set_longitude(data.longitude);
    pos.set_altitude_m(data.altitude_m);
    pos.set_satellites_visible(data.satellites_visible);
    pos.set_satellites_in_view(data.satellites_in_view);
    pos.set_fix_quality(data.fix_quality);
    pos.set_hdop(data.hdop);
    pos.set_fix_valid(data.fix_valid);
    // Publish the last-sentence timestamp even without a fix: it tells the UI
    // that the receiver is alive and how stale the telemetry is.
    if (data.timestamp.time_since_epoch().count() != 0) {
        auto ts = google::protobuf::util::TimeUtil::SecondsToTimestamp(
            std::chrono::duration_cast<std::chrono::seconds>(
                data.timestamp.time_since_epoch()).count());
        *pos.mutable_timestamp() = ts;
    }
    return pos;
}

grpc::Status GpsServiceImpl::GetGpsPosition(
    grpc::ServerContext* /*context*/,
    const google::protobuf::Empty* /*request*/,
    astro_mount::GpsPosition* response) {
    *response = currentPosition();
    return grpc::Status::OK;
}

grpc::Status GpsServiceImpl::SubscribeGpsPosition(
    grpc::ServerContext* context,
    const google::protobuf::Empty* /*request*/,
    grpc::ServerWriter<astro_mount::GpsPosition>* writer) {
    while (!context->IsCancelled()) {
        if (!writer->Write(currentPosition())) break;
        const int interval = std::clamp(poll_interval_seconds_.load(), 1, 60);
        for (int i = 0; i < interval * 10 && !context->IsCancelled(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    return grpc::Status::OK;
}

std::string GpsServiceImpl::getConfigJson() const {
    std::string text, error;
    if (!config_path_.empty() &&
        astro_mount::config::ServiceConfigManager::readTextFile(config_path_, text, error)) {
        return text;
    }
    return "{}";
}

bool GpsServiceImpl::applyConfigJson(const std::string& json_text,
                                     std::string& message) {
    nlohmann::json cfg;
    try {
        cfg = nlohmann::json::parse(json_text);
        if (!cfg.is_object()) {
            message = "GPS configuration must be a JSON object";
            return false;
        }
    } catch (const std::exception& e) {
        message = std::string("Invalid GPS configuration JSON: ") + e.what();
        return false;
    }

    std::unique_ptr<GpsReceiver> new_receiver;
    bool new_enabled = false;
    int new_poll = 1;
    std::string warning, error;
    if (!buildReceiver(cfg, new_receiver, new_enabled, new_poll, warning, error)) {
        message = error;
        return false;
    }

    std::unique_ptr<GpsReceiver> old_receiver;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_receiver = std::move(receiver_);
        receiver_ = std::move(new_receiver);
        enabled_ = new_enabled;
        poll_interval_seconds_ = new_poll;
    }
    if (old_receiver) old_receiver->shutdown();
    message = warning.empty() ? "GPS configuration applied" : warning;
    return true;
}

} // namespace astro_gps
