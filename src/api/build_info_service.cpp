#include "api/build_info_service.h"

#include <google/protobuf/empty.pb.h>

#include "version/build_info.h"

namespace astro_mount {
namespace api {

BuildInfoService::BuildInfoService(std::string service_name)
    : service_name_(std::move(service_name)) {}

grpc::Status BuildInfoService::GetBuildInfo(
    grpc::ServerContext* /*context*/,
    const google::protobuf::Empty* /*request*/,
    astro_mount::BuildInfo* response) {
    response->set_service(service_name_);
    response->set_version(ASTRO_MOUNT_BUILD_VERSION);
    response->set_git_commit(ASTRO_MOUNT_BUILD_COMMIT);
    response->set_git_dirty(ASTRO_MOUNT_BUILD_DIRTY);
    response->set_build_date(ASTRO_MOUNT_BUILD_DATE);
    response->set_build_timestamp(ASTRO_MOUNT_BUILD_TIMESTAMP);
    return grpc::Status::OK;
}

} // namespace api
} // namespace astro_mount
