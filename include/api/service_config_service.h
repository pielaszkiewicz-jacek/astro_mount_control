#ifndef SERVICE_CONFIG_SERVICE_H
#define SERVICE_CONFIG_SERVICE_H

#include <grpcpp/grpcpp.h>
#include "proto/service_config.grpc.pb.h"

namespace astro_mount {
namespace config {
class ServiceConfigManager;
} // namespace config

namespace api {

/**
 * @brief gRPC adapter for ServiceConfigManager.
 *
 * Registered on the controller's unified gRPC server (all in-process
 * subsystems) and on each standalone service server (single-service mode,
 * where an empty request.service selects the only registered service).
 */
class ServiceConfigService final : public astro_mount::ServiceConfigService::Service {
public:
    explicit ServiceConfigService(config::ServiceConfigManager& manager);

    grpc::Status ListServices(grpc::ServerContext* context,
                              const google::protobuf::Empty* request,
                              astro_mount::ServiceConfigList* response) override;

    grpc::Status GetConfig(grpc::ServerContext* context,
                           const astro_mount::ServiceConfigRequest* request,
                           astro_mount::ServiceConfigResponse* response) override;

    grpc::Status UpdateConfig(grpc::ServerContext* context,
                              const astro_mount::ServiceConfigUpdate* request,
                              astro_mount::ServiceConfigResponse* response) override;

private:
    std::string resolveService(const std::string& requested) const;

    config::ServiceConfigManager& manager_;
};

} // namespace api
} // namespace astro_mount

#endif // SERVICE_CONFIG_SERVICE_H
