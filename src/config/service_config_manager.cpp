#include "config/service_config_manager.h"
#include "logging/logger.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace astro_mount {
namespace config {

using json = nlohmann::json;

namespace {

std::string timestampSuffix() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d_%H-%M-%S");
    return oss.str();
}

} // namespace

void ServiceConfigManager::registerService(const std::string& name,
                                           const std::string& config_path,
                                           GetConfigFn getter,
                                           ApplyConfigFn applier,
                                           bool editable,
                                           bool hot_reload,
                                           bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    Entry entry;
    entry.status.name = name;
    entry.status.config_path = config_path;
    entry.status.editable = editable;
    entry.status.hot_reload = hot_reload;
    entry.status.enabled = enabled;
    entry.getter = std::move(getter);
    entry.applier = std::move(applier);
    services_[name] = std::move(entry);
}

void ServiceConfigManager::registerFileService(const std::string& name,
                                               const std::string& config_path,
                                               bool editable,
                                               bool hot_reload,
                                               bool enabled) {
    auto getter = [config_path](std::string& out, std::string& error) {
        if (config_path.empty()) {
            out = "{}";
            return true;
        }
        return ServiceConfigManager::readTextFile(config_path, out, error);
    };
    registerService(name, config_path, std::move(getter), nullptr,
                    editable, hot_reload, enabled);
}

void ServiceConfigManager::setEnabled(const std::string& name, bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = services_.find(name);
    if (it != services_.end()) {
        it->second.status.enabled = enabled;
    }
}

std::vector<ServiceConfigStatus> ServiceConfigManager::listServices() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ServiceConfigStatus> result;
    result.reserve(services_.size());
    for (const auto& kv : services_) {
        result.push_back(kv.second.status);
    }
    return result;
}

size_t ServiceConfigManager::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return services_.size();
}

std::string ServiceConfigManager::singleServiceName() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (services_.size() == 1) {
        return services_.begin()->first;
    }
    return {};
}

bool ServiceConfigManager::canonicalizeJsonObject(const std::string& json_text,
                                                  std::string& canonical,
                                                  std::string& error) {
    try {
        json parsed = json::parse(json_text);
        if (!parsed.is_object()) {
            error = "Configuration must be a JSON object";
            return false;
        }
        canonical = parsed.dump(4);
        canonical.push_back('\n');
        return true;
    } catch (const std::exception& e) {
        error = std::string("Invalid JSON: ") + e.what();
        return false;
    }
}

bool ServiceConfigManager::readTextFile(const std::string& path,
                                        std::string& out,
                                        std::string& error) {
    std::ifstream in(path);
    if (!in.is_open()) {
        error = "Cannot open config file: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

bool ServiceConfigManager::writeFileRaw(const std::string& path,
                                        const std::string& text,
                                        std::string& error) {
    try {
        std::filesystem::path p(path);
        if (p.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
        }
        const std::string tmp = path + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                error = "Cannot open temporary file for writing: " + tmp;
                return false;
            }
            out << text;
            out.flush();
            if (!out.good()) {
                error = "Write failed: " + tmp;
                return false;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::error_code rm_ec;
            std::filesystem::remove(tmp, rm_ec);
            error = "Cannot replace config file '" + path + "': " + ec.message();
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        error = std::string("File write error: ") + e.what();
        return false;
    }
}

bool ServiceConfigManager::writeJsonFileWithBackup(const std::string& path,
                                                   const std::string& json_text,
                                                   std::string& error) {
    if (path.empty()) {
        error = "Empty config path";
        return false;
    }

    // Backup the existing file to <config dir>/../backup/<stem>_<timestamp>.json
    // (same convention as MountController::saveConfigToFile).
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        std::filesystem::path cfg(path);
        std::filesystem::path backup_dir;
        if (cfg.parent_path().has_parent_path()) {
            backup_dir = cfg.parent_path().parent_path() / "backup";
        } else {
            backup_dir = cfg.parent_path() / "backup";
        }
        std::filesystem::create_directories(backup_dir, ec);
        if (!ec) {
            std::string base = cfg.stem().string() + "_" + timestampSuffix();
            std::filesystem::path backup = backup_dir / (base + ".json");
            int counter = 1;
            while (std::filesystem::exists(backup, ec)) {
                backup = backup_dir / (base + "_" + std::to_string(counter++) + ".json");
            }
            std::filesystem::copy_file(path, backup,
                                       std::filesystem::copy_options::overwrite_existing,
                                       ec);
            if (ec) {
                error = "Cannot create config backup: " + ec.message();
                return false;
            }
        }
    }

    return writeFileRaw(path, json_text, error);
}

ServiceConfigData ServiceConfigManager::getConfig(const std::string& name) const {
    ServiceConfigData data;
    data.service = name;

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = services_.find(name);
    if (it == services_.end()) {
        data.code = ServiceConfigData::Code::NotFound;
        data.message = "Unknown service: " + name;
        return data;
    }

    const Entry& entry = it->second;
    data.config_path = entry.status.config_path;

    std::string error;
    std::string json_text;
    bool ok = false;
    if (entry.getter) {
        ok = entry.getter(json_text, error);
    }
    if (!ok) {
        // Fall back to the file on disk (file-only registration / getter error).
        if (!entry.status.config_path.empty()) {
            std::string file_error;
            if (readTextFile(entry.status.config_path, json_text, file_error)) {
                ok = true;
                error.clear();
            } else if (error.empty()) {
                error = file_error;
            }
        }
    }
    if (!ok) {
        data.code = ServiceConfigData::Code::ApplyFailed;
        data.message = error.empty() ? "Failed to read configuration" : error;
        return data;
    }

    // Normalise to a valid JSON object when possible; return raw text if the
    // file is missing/empty (e.g. a service that has not written its config).
    if (json_text.empty()) {
        json_text = "{}";
    }
    data.json_config = json_text;
    data.applied = true;
    data.code = ServiceConfigData::Code::Ok;
    return data;
}

ServiceConfigData ServiceConfigManager::updateConfig(const std::string& name,
                                                     const std::string& json_text,
                                                     bool persist) {
    ServiceConfigData data;
    data.service = name;

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = services_.find(name);
    if (it == services_.end()) {
        data.code = ServiceConfigData::Code::NotFound;
        data.message = "Unknown service: " + name;
        return data;
    }
    Entry& entry = it->second;
    data.config_path = entry.status.config_path;

    if (!entry.status.editable) {
        data.code = ServiceConfigData::Code::NotEditable;
        data.message = "Service '" + name + "' configuration is read-only";
        return data;
    }

    std::string canonical;
    std::string error;
    if (!canonicalizeJsonObject(json_text, canonical, error)) {
        data.code = ServiceConfigData::Code::InvalidJson;
        data.message = error;
        return data;
    }
    data.json_config = canonical;

    // Keep the previous file contents for rollback.
    std::string old_file_text;
    bool had_old_file = false;
    if (!entry.status.config_path.empty()) {
        std::string read_error;
        had_old_file = readTextFile(entry.status.config_path, old_file_text, read_error);
    }

    if (persist && !entry.status.config_path.empty()) {
        if (!writeJsonFileWithBackup(entry.status.config_path, canonical, error)) {
            data.code = ServiceConfigData::Code::WriteFailed;
            data.message = error;
            return data;
        }
    }

    bool restart_required = false;
    std::string apply_message;
    bool applied = true;
    if (entry.applier) {
        applied = entry.applier(canonical, apply_message, restart_required);
    }

    if (!applied) {
        // Roll back the file and re-apply the previous configuration.
        if (persist && !entry.status.config_path.empty()) {
            std::string rollback_error;
            if (had_old_file) {
                writeFileRaw(entry.status.config_path, old_file_text, rollback_error);
            } else {
                std::error_code rm_ec;
                std::filesystem::remove(entry.status.config_path, rm_ec);
            }
            if (entry.applier && had_old_file) {
                std::string restore_msg;
                bool restore_restart = false;
                entry.applier(old_file_text, restore_msg, restore_restart);
            }
        }
        data.code = ServiceConfigData::Code::ApplyFailed;
        data.applied = false;
        data.message = apply_message.empty() ? "Service rejected the configuration"
                                             : apply_message;
        return data;
    }

    data.applied = true;
    data.code = ServiceConfigData::Code::Ok;
    if (!entry.status.hot_reload) {
        restart_required = true;
    }
    data.restart_required = restart_required;
    if (!apply_message.empty()) {
        data.message = apply_message;
    } else if (restart_required) {
        data.message = "Configuration saved; restart the service/controller to apply";
    } else {
        data.message = "Configuration applied";
    }

    logging::Logger::get("config")->info(
        "Service '{}' configuration updated (path={}, applied={}, restart_required={})",
        name, entry.status.config_path, data.applied, data.restart_required);
    return data;
}

} // namespace config
} // namespace astro_mount
