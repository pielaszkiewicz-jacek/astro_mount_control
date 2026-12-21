#ifndef BUILD_INFO_SERVICE_H
#define BUILD_INFO_SERVICE_H

#include <string>

#include <grpcpp/grpcpp.h>
#include "proto/build_info.grpc.pb.h"

namespace astro_mount {
namespace api {

/**
 * @brief gRPC adapter exposing the compile-time build/version metadata.
 *
 * Registered on the controller's unified gRPC server and on every standalone
 * service server.  The values are read from the generated
 * version/build_info.h header, which is injected at build time from git.
 */
class BuildInfoService final : public astro_mount::BuildInfoService::Service {
public:
    explicit BuildInfoService(std::string service_name);

    grpc::Status GetBuildInfo(grpc::ServerContext* context,
                              const google::protobuf::Empty* request,
                              astro_mount::BuildInfo* response) override;

private:
    std::string service_name_;
};

} // namespace api
} // namespace astro_mount

#endif // BUILD_INFO_SERVICE_H
