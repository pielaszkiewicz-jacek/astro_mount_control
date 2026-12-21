#include "weather/include/weather_server.h"
#include "weather/include/weather_service_impl.h"
#include "config/service_config_manager.h"
#include "api/service_config_service.h"
#include "api/build_info_service.h"
#include <grpcpp/grpcpp.h>
#include <fstream>
#include <iostream>

namespace astro_weather {

WeatherServer::WeatherServer(const std::string& server_address,
                             const std::string& weather_config_path,
                             bool enable_ssl,
                             const std::string& ssl_cert_path,
                             const std::string& ssl_key_path)
    : server_address_(server_address),
      weather_config_path_(weather_config_path),
      enable_ssl_(enable_ssl),
      ssl_cert_path_(ssl_cert_path),
      ssl_key_path_(ssl_key_path) {
}

WeatherServer::~WeatherServer() {
    Stop();
}

bool WeatherServer::Start() {
    try {
        // Create the service implementation (initialises weather monitor)
        service_ = std::make_unique<WeatherServiceImpl>(weather_config_path_);

        // Generic per-service configuration API.
        config_manager_ = std::make_unique<astro_mount::config::ServiceConfigManager>();
        config_manager_->registerService(
            "weather", weather_config_path_,
            [this](std::string& out, std::string& /*error*/) {
                out = service_->getConfigJson();
                return true;
            },
            [this](const std::string& json, std::string& msg, bool& /*restart*/) {
                return service_->applyConfigJson(json, msg);
            },
            true, true, true);
        config_service_ =
            std::make_unique<astro_mount::api::ServiceConfigService>(*config_manager_);
        build_info_service_ =
            std::make_unique<astro_mount::api::BuildInfoService>("weather");

        grpc::ServerBuilder builder;

        // Conditionally use SSL or insecure credentials
        if (enable_ssl_) {
            std::string cert, key;
            std::ifstream cert_file(ssl_cert_path_);
            std::ifstream key_file(ssl_key_path_);

            if (!cert_file.is_open() || !key_file.is_open()) {
                std::cerr << "[WeatherServer] Failed to open SSL cert/key files\n";
                return false;
            }

            cert = std::string(std::istreambuf_iterator<char>(cert_file), {});
            key = std::string(std::istreambuf_iterator<char>(key_file), {});

            grpc::SslServerCredentialsOptions::PemKeyCertPair key_cert_pair;
            key_cert_pair.private_key = key;
            key_cert_pair.cert_chain = cert;

            grpc::SslServerCredentialsOptions ssl_opts;
            ssl_opts.pem_key_cert_pairs.push_back(key_cert_pair);

            auto creds = grpc::SslServerCredentials(ssl_opts);
            builder.AddListeningPort(server_address_, creds);
        } else {
            builder.AddListeningPort(server_address_, grpc::InsecureServerCredentials());
        }

        builder.RegisterService(service_.get());
        builder.RegisterService(config_service_.get());
        builder.RegisterService(build_info_service_.get());

        // Allow reasonable message sizes
        builder.SetMaxReceiveMessageSize(4 * 1024 * 1024);
        builder.SetMaxSendMessageSize(4 * 1024 * 1024);

        server_ = builder.BuildAndStart();
        if (!server_) {
            std::cerr << "[WeatherServer] Failed to build and start gRPC server\n";
            return false;
        }

        std::cout << "[WeatherServer] Listening on " << server_address_ << "\n";
        return true;

    } catch (const std::exception& e) {
        std::cerr << "[WeatherServer] Startup error: " << e.what() << "\n";
        return false;
    }
}

void WeatherServer::Stop() {
    if (server_) {
        server_->Shutdown();
        server_.reset();
    }
    config_service_.reset();
    service_.reset();
    config_manager_.reset();
}

void WeatherServer::Wait() {
    if (server_) {
        server_->Wait();
    }
}

} // namespace astro_weather
