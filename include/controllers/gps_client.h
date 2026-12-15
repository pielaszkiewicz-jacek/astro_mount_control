#ifndef GPS_CLIENT_H
#define GPS_CLIENT_H

#include <memory>
#include <string>
#include <grpcpp/grpcpp.h>
#include "proto/gps.grpc.pb.h"

namespace astro_mount {
namespace controllers {

/**
 * @brief gRPC client for the standalone GPS service (default port 50059).
 *
 * Thread-safe usage: each call creates its own ClientContext. The client is
 * independent of the weather service after the service split.
 */
class GpsClient {
public:
    explicit GpsClient(const std::string& server_address);
    ~GpsClient();

    GpsClient(const GpsClient&) = delete;
    GpsClient& operator=(const GpsClient&) = delete;

    /**
     * @brief Get the latest GPS fix (synchronous RPC, 5 s deadline).
     * @return True if the RPC succeeded. A successful RPC may still carry an
     *         invalid fix — check position->fix_valid().
     */
    bool getGpsPosition(astro_mount::GpsPosition* position);

private:
    std::string server_address_;
    std::unique_ptr<astro_mount::GpsService::Stub> stub_;
};

} // namespace controllers
} // namespace astro_mount

#endif // GPS_CLIENT_H
