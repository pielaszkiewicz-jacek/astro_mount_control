#ifndef GPS_SERVICE_IMPL_H
#define GPS_SERVICE_IMPL_H

#include <memory>
#include <atomic>
#include <mutex>
#include <string>
#include <grpcpp/grpcpp.h>
#include "proto/gps.grpc.pb.h"

namespace astro_mount {
namespace weather {
class GpsReceiver;
} // namespace weather
} // namespace astro_mount

namespace astro_gps {

/**
 * @brief Implementation of the standalone GpsService gRPC interface.
 *
 * Owns the GPS receiver (NMEA serial or simulated) and is completely
 * independent of the weather service. Exposes GetGpsPosition and a
 * SubscribeGpsPosition stream, plus the generic per-service config API.
 */
class GpsServiceImpl final : public astro_mount::GpsService::Service {
public:
    explicit GpsServiceImpl(const std::string& config_path);
    ~GpsServiceImpl() override;

    grpc::Status GetGpsPosition(grpc::ServerContext* context,
                                const google::protobuf::Empty* request,
                                astro_mount::GpsPosition* response) override;

    grpc::Status SubscribeGpsPosition(
        grpc::ServerContext* context,
        const google::protobuf::Empty* request,
        grpc::ServerWriter<astro_mount::GpsPosition>* writer) override;

    /// Generic service configuration API (ServiceConfigManager).
    std::string getConfigJson() const;
    bool applyConfigJson(const std::string& json, std::string& message);

private:
    /// Read the current receiver state as a protobuf (invalid fix when absent).
    astro_mount::GpsPosition currentPosition() const;

    std::string config_path_;
    std::unique_ptr<astro_mount::weather::GpsReceiver> receiver_;
    bool enabled_{false};
    std::atomic<int> poll_interval_seconds_{1};
    mutable std::mutex mutex_;
};

} // namespace astro_gps

#endif // GPS_SERVICE_IMPL_H
