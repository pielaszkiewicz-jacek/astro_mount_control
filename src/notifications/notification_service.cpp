#include "notifications/notification_service.h"
#include "config/service_config_manager.h"
#include <chrono>
#include <google/protobuf/util/json_util.h>

namespace astro_mount {
namespace notifications {

NotificationServiceImpl::NotificationServiceImpl(std::shared_ptr<NotificationEngine> engine,
                                                 const std::string& config_path)
    : engine_(std::move(engine)), config_path_(config_path) {
    if (!config_path_.empty()) {
        std::string text, error;
        if (config::ServiceConfigManager::readTextFile(config_path_, text, error)) {
            astro_mount::NotificationConfig cfg;
            auto st = google::protobuf::util::JsonStringToMessage(text, &cfg);
            if (st.ok()) {
                current_config_ = cfg;
                has_config_ = true;
                if (engine_) engine_->configure(current_config_);
            }
        }
    }
}

std::string NotificationServiceImpl::getConfigJson() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    if (!has_config_) return "{}";
    std::string out;
    auto st = google::protobuf::util::MessageToJsonString(current_config_, &out);
    if (!st.ok()) return "{}";
    out.push_back('\n');
    return out;
}

bool NotificationServiceImpl::applyConfigJson(const std::string& json_text,
                                              std::string& message) {
    if (!engine_) {
        message = "Notification engine not initialized";
        return false;
    }
    astro_mount::NotificationConfig cfg;
    auto st = google::protobuf::util::JsonStringToMessage(json_text, &cfg);
    if (!st.ok()) {
        message = "Invalid notification configuration: " + st.ToString();
        return false;
    }
    std::lock_guard<std::mutex> lock(config_mutex_);
    engine_->configure(cfg);
    current_config_ = cfg;
    has_config_ = true;
    message = "Notification configuration applied";
    return true;
}

grpc::Status NotificationServiceImpl::ConfigureNotifications(
    grpc::ServerContext* context,
    const astro_mount::NotificationConfig* request,
    google::protobuf::Empty* response) {

    if (!engine_) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            "Notification engine not initialized");
    }

    engine_->configure(*request);
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        current_config_ = *request;
        has_config_ = true;
    }

    // Persist the configuration so it survives a controller restart when a
    // config file was configured for the notification service.
    if (!config_path_.empty()) {
        std::string json_text;
        auto st = google::protobuf::util::MessageToJsonString(*request, &json_text);
        if (!st.ok()) {
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "Failed to serialise notification configuration: " + st.ToString());
        }
        json_text.push_back('\n');
        std::string error;
        if (!config::ServiceConfigManager::writeJsonFileWithBackup(
                config_path_, json_text, error)) {
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "Failed to save notification configuration: " + error);
        }
    }
    return grpc::Status::OK;
}

grpc::Status NotificationServiceImpl::GetNotificationStatus(
    grpc::ServerContext* context,
    const google::protobuf::Empty* request,
    astro_mount::NotificationStatus* response) {

    if (!engine_) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            "Notification engine not initialized");
    }

    *response = engine_->getStatus();
    return grpc::Status::OK;
}

grpc::Status NotificationServiceImpl::SendTestNotification(
    grpc::ServerContext* context,
    const astro_mount::TestNotificationRequest* request,
    google::protobuf::Empty* response) {

    if (!engine_) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            "Notification engine not initialized");
    }

    std::string message = request->message().empty()
        ? "Test notification from Astro Mount Controller"
        : request->message();

    engine_->sendTestNotification(message);
    return grpc::Status::OK;
}

grpc::Status NotificationServiceImpl::SubscribeToEvents(
    grpc::ServerContext* context,
    const astro_mount::EventSubscription* request,
    grpc::ServerWriter<astro_mount::NotificationEvent>* writer) {

    if (!engine_) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            "Notification engine not initialized");
    }

    // Subscribe to all events and stream them to the client
    int subscription_id = engine_->subscribe(
        [writer](const NotificationEvent& event) {
            astro_mount::NotificationEvent proto;
            proto.set_id(event.id);

            auto timestamp = std::chrono::system_clock::to_time_t(event.timestamp);
            auto proto_time = proto.mutable_timestamp();
            proto_time->set_seconds(timestamp);
            proto_time->set_nanos(0);

            proto.set_severity(static_cast<astro_mount::EventSeverity>(event.severity));
            proto.set_category(static_cast<astro_mount::EventCategory>(event.category));
            proto.set_source(event.source);
            proto.set_title(event.title);
            proto.set_message(event.message);

            writer->Write(proto);
        }
    );

    // Keep the RPC active until the client disconnects
    while (!context->IsCancelled()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    engine_->unsubscribe(subscription_id);
    return grpc::Status::OK;
}

} // namespace notifications
} // namespace astro_mount
