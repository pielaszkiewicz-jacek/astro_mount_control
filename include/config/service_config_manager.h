#ifndef SERVICE_CONFIG_MANAGER_H
#define SERVICE_CONFIG_MANAGER_H

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace astro_mount {
namespace config {

/**
 * @brief Descriptor returned when listing configurable services.
 */
struct ServiceConfigStatus {
    std::string name;
    std::string config_path;
    bool editable{true};
    bool hot_reload{true};
    bool enabled{true};
};

/**
 * @brief Result of a GetConfig / UpdateConfig operation.
 */
struct ServiceConfigData {
    enum class Code {
        Ok = 0,
        NotFound,
        NotEditable,
        InvalidJson,
        WriteFailed,
        ApplyFailed
    };

    Code code{Code::Ok};
    std::string service;
    std::string json_config;
    std::string config_path;
    bool applied{false};
    bool restart_required{false};
    std::string message;
};

/**
 * @brief Central registry for per-service JSON configuration.
 *
 * Each entry binds a stable service name to:
 *  - its JSON config file on disk (persisted atomically with a backup),
 *  - a getter returning the current effective JSON,
 *  - an applier that validates and applies a new JSON document live.
 *
 * UpdateConfig() validates the JSON, writes the file (unless persist=false),
 * invokes the applier and rolls the file back when the applier fails. The
 * applier never receives responsibility for writing the file.
 */
class ServiceConfigManager {
public:
    /// Returns the effective JSON (true on success) or an error message.
    using GetConfigFn = std::function<bool(std::string& json, std::string& error)>;
    /// Validates and applies JSON that has already been written to disk.
    /// Sets restart_required/message; returns false on failure.
    using ApplyConfigFn = std::function<bool(const std::string& json,
                                             std::string& message,
                                             bool& restart_required)>;

    ServiceConfigManager() = default;

    /**
     * @brief Register a service configuration handler.
     *
     * @param name Stable service name (e.g. "dome", "weather").
     * @param config_path Path to the JSON file persisted on disk.
     * @param getter Getter for the effective configuration (may be empty, in
     *               which case the file contents are returned).
     * @param applier Live reconfigure callback (may be empty for file-only
     *                services that require a restart).
     * @param editable Whether UpdateConfig is allowed.
     * @param hot_reload Whether changes are applied without a restart.
     * @param enabled Whether the subsystem is currently active.
     */
    void registerService(const std::string& name,
                         const std::string& config_path,
                         GetConfigFn getter,
                         ApplyConfigFn applier,
                         bool editable = true,
                         bool hot_reload = true,
                         bool enabled = true);

    /// Convenience registration for a file-only service (no live reload).
    void registerFileService(const std::string& name,
                             const std::string& config_path,
                             bool editable = true,
                             bool hot_reload = false,
                             bool enabled = true);

    /// Update the enabled flag after a subsystem is created/destroyed.
    void setEnabled(const std::string& name, bool enabled);

    /// List all registered services.
    std::vector<ServiceConfigStatus> listServices() const;

    /// Number of registered services.
    size_t size() const;

    /// Name of the only registered service (empty when 0 or >1 services).
    std::string singleServiceName() const;

    /// Read the effective configuration of a service.
    ServiceConfigData getConfig(const std::string& name) const;

    /**
     * @brief Validate, persist and apply a new configuration document.
     *
     * The JSON document must be a JSON object. The file is written atomically
     * (previous file copied to config/backup) before the applier runs. When the
     * applier rejects the configuration the previous file is restored and the
     * previous configuration is re-applied.
     */
    ServiceConfigData updateConfig(const std::string& name,
                                   const std::string& json_text,
                                   bool persist = true);

    /// Read a text file (helper used by getters).
    static bool readTextFile(const std::string& path, std::string& out,
                             std::string& error);

    /// Write JSON atomically with a timestamped backup (helper for services
    /// that persist their own runtime updates outside UpdateConfig, e.g.
    /// weather rules).
    static bool writeJsonFileWithBackup(const std::string& path,
                                        const std::string& json_text,
                                        std::string& error);

private:
    struct Entry {
        ServiceConfigStatus status;
        GetConfigFn getter;
        ApplyConfigFn applier;
    };

    /// Convert any string to canonical pretty JSON (validates object syntax).
    static bool canonicalizeJsonObject(const std::string& json_text,
                                       std::string& canonical,
                                       std::string& error);

    static bool writeFileRaw(const std::string& path,
                             const std::string& text,
                             std::string& error);

    mutable std::mutex mutex_;
    std::map<std::string, Entry> services_;
};

} // namespace config
} // namespace astro_mount

#endif // SERVICE_CONFIG_MANAGER_H
