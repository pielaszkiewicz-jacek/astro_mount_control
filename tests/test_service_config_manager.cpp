#include "config/service_config_manager.h"
#include "logging/logger.h"
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace astro_mount {
namespace config {
namespace test {

using json = nlohmann::json;

class ServiceConfigManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        logging::Logger::init("");
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        tmp_dir_ = std::filesystem::temp_directory_path() /
                   ("astro_mount_svc_cfg_test_" + std::to_string(stamp));
        std::filesystem::create_directories(tmp_dir_ / "config" / "sample");
        config_path_ = (tmp_dir_ / "config" / "sample" / "sample.json").string();
        writeFile(config_path_, R"({"value": 1})");
    }

    void TearDown() override {
        std::filesystem::remove_all(tmp_dir_);
        logging::Logger::shutdown();
    }

    static void writeFile(const std::string& path, const std::string& text) {
        std::ofstream out(path);
        out << text;
    }

    static std::string readFile(const std::string& path) {
        std::ifstream in(path);
        return std::string((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    }

    std::filesystem::path tmp_dir_;
    std::string config_path_;
};

TEST_F(ServiceConfigManagerTest, NotFoundForUnknownService) {
    ServiceConfigManager mgr;
    auto data = mgr.getConfig("nope");
    EXPECT_EQ(data.code, ServiceConfigData::Code::NotFound);

    auto upd = mgr.updateConfig("nope", R"({"x":1})");
    EXPECT_EQ(upd.code, ServiceConfigData::Code::NotFound);
}

TEST_F(ServiceConfigManagerTest, UpdatePersistsAndApplies) {
    ServiceConfigManager mgr;
    int value = 1;

    mgr.registerService(
        "sample", config_path_,
        [&value](std::string& out, std::string&) {
            out = json{{"value", value}}.dump();
            return true;
        },
        [&value](const std::string& json_text, std::string& msg, bool& restart) {
            auto j = json::parse(json_text);
            if (j.value("value", 0) <= 0) {
                msg = "value must be > 0";
                return false;
            }
            value = j["value"].get<int>();
            restart = true;
            msg = "applied";
            return true;
        });

    auto data = mgr.updateConfig("sample", R"({"value": 42})");
    ASSERT_EQ(data.code, ServiceConfigData::Code::Ok);
    EXPECT_TRUE(data.applied);
    EXPECT_TRUE(data.restart_required);
    EXPECT_EQ(data.message, "applied");
    EXPECT_EQ(value, 42);
    EXPECT_NE(readFile(config_path_).find("42"), std::string::npos);

    // A timestamped backup must exist under config/backup.
    int backups = 0;
    std::filesystem::path backup_dir = tmp_dir_ / "config" / "backup";
    if (std::filesystem::exists(backup_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(backup_dir)) {
            if (entry.path().extension() == ".json") backups++;
        }
    }
    EXPECT_GE(backups, 1);

    auto got = mgr.getConfig("sample");
    ASSERT_EQ(got.code, ServiceConfigData::Code::Ok);
    EXPECT_NE(got.json_config.find("42"), std::string::npos);
}

TEST_F(ServiceConfigManagerTest, FailedApplyRollsBackFileAndState) {
    ServiceConfigManager mgr;
    int value = 1;

    mgr.registerService(
        "sample", config_path_,
        [&value](std::string& out, std::string&) {
            out = json{{"value", value}}.dump();
            return true;
        },
        [&value](const std::string& json_text, std::string& msg, bool&) {
            auto j = json::parse(json_text);
            int v = j.value("value", 0);
            if (v == 3) {
                msg = "value 3 rejected";
                return false;
            }
            value = v;
            return true;
        });

    auto data = mgr.updateConfig("sample", R"({"value": 3})");
    EXPECT_EQ(data.code, ServiceConfigData::Code::ApplyFailed);
    EXPECT_FALSE(data.applied);
    EXPECT_EQ(value, 1);
    EXPECT_NE(readFile(config_path_).find("\"value\": 1"), std::string::npos);
}

TEST_F(ServiceConfigManagerTest, InvalidJsonAndReadOnlyAreRejected) {
    ServiceConfigManager mgr;
    mgr.registerFileService("editable", config_path_, true, false, true);
    mgr.registerFileService("ro", config_path_, false, false, true);

    auto bad = mgr.updateConfig("editable", "{not-json");
    EXPECT_EQ(bad.code, ServiceConfigData::Code::InvalidJson);

    auto arr = mgr.updateConfig("editable", "[1,2,3]");
    EXPECT_EQ(arr.code, ServiceConfigData::Code::InvalidJson);

    auto ro = mgr.updateConfig("ro", R"({"value": 2})");
    EXPECT_EQ(ro.code, ServiceConfigData::Code::NotEditable);
}

TEST_F(ServiceConfigManagerTest, FileOnlyServiceRequiresRestart) {
    ServiceConfigManager mgr;
    mgr.registerFileService("fileonly", config_path_, true, false, true);

    auto data = mgr.updateConfig("fileonly", R"({"value": 7})");
    ASSERT_EQ(data.code, ServiceConfigData::Code::Ok);
    EXPECT_TRUE(data.applied);
    EXPECT_TRUE(data.restart_required);
    EXPECT_NE(readFile(config_path_).find("7"), std::string::npos);

    auto got = mgr.getConfig("fileonly");
    ASSERT_EQ(got.code, ServiceConfigData::Code::Ok);
    EXPECT_EQ(json::parse(got.json_config)["value"], 7);
}

} // namespace test
} // namespace config
} // namespace astro_mount
