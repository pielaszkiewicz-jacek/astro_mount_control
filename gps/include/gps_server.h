#ifndef GPS_SERVER_H
#define GPS_SERVER_H

#include <memory>
#include <string>
#include <grpcpp/grpcpp.h>

namespace astro_mount {
namespace config { class ServiceConfigManager; }
namespace api { class ServiceConfigService; }
namespace api { class BuildInfoService; }
} // namespace astro_mount

namespace astro_gps {

class GpsServiceImpl;

/**
 * @brief gRPC server for the standalone GPS receiver service.
 *
 * Runs as an independent process (default port 50059), separate from the
 * weather service. Exposes the GPS position RPCs and the generic per-service
 * configuration API.
 */
class GpsServer {
public:
    GpsServer(const std::string& server_address,
              const std::string& gps_config_path,
              bool enable_ssl = false,
              const std::string& ssl_cert_path = "",
              const std::string& ssl_key_path = "");
    ~GpsServer();

    bool Start();
    void Stop();
    void Wait();

    GpsServer(const GpsServer&) = delete;
    GpsServer& operator=(const GpsServer&) = delete;
    GpsServer(GpsServer&&) = delete;
    GpsServer& operator=(GpsServer&&) = delete;

private:
    std::string server_address_;
    std::string gps_config_path_;
    bool enable_ssl_;
    std::string ssl_cert_path_;
    std::string ssl_key_path_;
    std::unique_ptr<GpsServiceImpl> service_;
    std::unique_ptr<astro_mount::config::ServiceConfigManager> config_manager_;
    std::unique_ptr<astro_mount::api::ServiceConfigService> config_service_;
    std::unique_ptr<astro_mount::api::BuildInfoService> build_info_service_;
    std::unique_ptr<grpc::Server> server_;
};

} // namespace astro_gps

#endif // GPS_SERVER_H
