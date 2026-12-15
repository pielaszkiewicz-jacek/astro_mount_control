#include "api/service_config_service.h"
#include "config/service_config_manager.h"

#include <google/protobuf/empty.pb.h>

namespace astro_mount {
namespace api {

ServiceConfigService::ServiceConfigService(config::ServiceConfigManager& manager)
    : manager_(manager) {}

std::string ServiceConfigService::resolveService(const std::string& requested) const {
    if (!requested.empty()) {
        return requested;
    }
    // Standalone servers (weather/power/sequencer) register a single entry and
    // accept requests without an explicit service name.
    return manager_.singleServiceName();
}

grpc::Status ServiceConfigService::ListServices(
    grpc::ServerContext* /*context*/,
    const google::protobuf::Empty* /*request*/,
    astro_mount::ServiceConfigList* response) {
    for (const auto& info : manager_.listServices()) {
        auto* item = response->add_services();
        item->set_service(info.name);
        item->set_config_path(info.config_path);
        item->set_editable(info.editable);
        item->set_hot_reload(info.hot_reload);
        item->set_enabled(info.enabled);
    }
    return grpc::Status::OK;
}

grpc::Status ServiceConfigService::GetConfig(
    grpc::ServerContext* /*context*/,
    const astro_mount::ServiceConfigRequest* request,
    astro_mount::ServiceConfigResponse* response) {
    const std::string service = resolveService(request->service());
    if (service.empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "Missing service name");
    }

    auto data = manager_.getConfig(service);
    switch (data.code) {
        case config::ServiceConfigData::Code::NotFound:
            return grpc::Status(grpc::StatusCode::NOT_FOUND, data.message);
        case config::ServiceConfigData::Code::ApplyFailed:
            return grpc::Status(grpc::StatusCode::INTERNAL, data.message);
        default:
            break;
    }

    response->set_service(data.service);
    response->set_json_config(data.json_config);
    response->set_config_path(data.config_path);
    response->set_applied(true);
    response->set_restart_required(false);
    response->set_message(data.message);
    return grpc::Status::OK;
}

grpc::Status ServiceConfigService::UpdateConfig(
    grpc::ServerContext* /*context*/,
    const astro_mount::ServiceConfigUpdate* request,
    astro_mount::ServiceConfigResponse* response) {
    const std::string service = resolveService(request->service());
    if (service.empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "Missing service name");
    }

    const bool persist = !request->dry_run();
    auto data = manager_.updateConfig(service, request->json_config(), persist);
    switch (data.code) {
        case config::ServiceConfigData::Code::NotFound:
            return grpc::Status(grpc::StatusCode::NOT_FOUND, data.message);
        case config::ServiceConfigData::Code::NotEditable:
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, data.message);
        case config::ServiceConfigData::Code::InvalidJson:
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, data.message);
        case config::ServiceConfigData::Code::WriteFailed:
            return grpc::Status(grpc::StatusCode::INTERNAL, data.message);
        case config::ServiceConfigData::Code::ApplyFailed:
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, data.message);
        case config::ServiceConfigData::Code::Ok:
            break;
    }

    response->set_service(data.service);
    response->set_json_config(data.json_config);
    response->set_config_path(data.config_path);
    response->set_applied(data.applied);
    response->set_restart_required(data.restart_required);
    response->set_message(data.message);
    return grpc::Status::OK;
}

} // namespace api
} // namespace astro_mount
