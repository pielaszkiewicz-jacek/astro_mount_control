#include "controllers/gps_client.h"
#include <chrono>
#include <iostream>

namespace astro_mount {
namespace controllers {

GpsClient::GpsClient(const std::string& server_address)
    : server_address_(server_address) {
    try {
        auto channel = grpc::CreateChannel(server_address_,
                                           grpc::InsecureChannelCredentials());
        stub_ = astro_mount::GpsService::NewStub(channel);
    } catch (const std::exception& e) {
        std::cerr << "[GpsClient] Failed to create gRPC channel: " << e.what() << "\n";
    }
}

GpsClient::~GpsClient() = default;

bool GpsClient::getGpsPosition(astro_mount::GpsPosition* position) {
    if (!stub_ || !position) return false;

    grpc::ClientContext context;
    google::protobuf::Empty request;

    std::chrono::system_clock::time_point deadline =
        std::chrono::system_clock::now() + std::chrono::seconds(5);
    context.set_deadline(deadline);

    auto rpc_status = stub_->GetGpsPosition(&context, request, position);
    if (rpc_status.ok()) {
        return true;
    }
    return false;
}

} // namespace controllers
} // namespace astro_mount
