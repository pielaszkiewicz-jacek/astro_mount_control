/**
 * GPS Receiver Server - Standalone process
 *
 * Independent GPS service (default gRPC port 50059) that owns the GPS
 * receiver (NMEA serial or simulated) and exposes GetGpsPosition /
 * SubscribeGpsPosition plus the generic per-service configuration API.
 * Completely separate from the weather service (port 50055).
 */

#include "gps/include/gps_server.h"
#include <iostream>
#include <csignal>
#include <cstdlib>
#include <unistd.h>

volatile sig_atomic_t stop_flag = 0;

static void signal_handler(int signum) {
    stop_flag = 1;
}

int main(int argc, char* argv[]) {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    std::string server_address = "0.0.0.0:50059";
    std::string gps_config = "config/gps/gps_config.json";
    bool enable_ssl = false;
    std::string ssl_cert;
    std::string ssl_key;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--address" && i + 1 < argc) {
            server_address = argv[++i];
        } else if (arg == "--config" && i + 1 < argc) {
            gps_config = argv[++i];
        } else if (arg == "--ssl" && i + 1 < argc) {
            enable_ssl = true;
            ssl_cert = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                ssl_key = argv[++i];
            }
        } else if (arg == "--help") {
            std::cout << "Usage: " << argv[0] << " [options]\n";
            std::cout << "Options:\n";
            std::cout << "  --address HOST:PORT  Server address (default: 0.0.0.0:50059)\n";
            std::cout << "  --config PATH        GPS config file (default: config/gps/gps_config.json)\n";
            std::cout << "  --ssl CERT KEY       Enable TLS with cert and key files\n";
            std::cout << "  --help               Show this help message\n";
            return 0;
        }
    }

    std::cout << "Starting GPS Receiver Server\n";
    std::cout << "  Server address: " << server_address << "\n";
    std::cout << "  GPS config:     " << gps_config << "\n";

    try {
        astro_gps::GpsServer server(server_address, gps_config,
                                    enable_ssl, ssl_cert, ssl_key);
        if (!server.Start()) {
            std::cerr << "Failed to start GPS server\n";
            return 1;
        }
        std::cout << "GPS server started successfully\n";
        std::cout << "Press Ctrl+C to stop\n";

        while (!stop_flag) {
            sleep(1);
        }

        std::cout << "\nShutting down GPS server...\n";
        server.Stop();
        std::cout << "GPS server stopped\n";
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}
