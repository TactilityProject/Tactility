// SPDX-License-Identifier: Apache-2.0
#include <wifi/wifi_settings.h>
#include <wifi/private/wifi_service.h>

#include <tactility/log.h>
#include <tactility/paths.h>
#include <tactility/properties_file.h>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <dirent.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

constexpr auto* TAG = "wifi_provisioning";

constexpr auto* AP_FILE_SUFFIX = ".ap.properties";
constexpr auto* AP_PROPERTIES_KEY_SSID = "ssid";
constexpr auto* AP_PROPERTIES_KEY_PASSWORD = "password";
constexpr auto* AP_PROPERTIES_KEY_AUTO_CONNECT = "autoConnect";
constexpr auto* AP_PROPERTIES_KEY_CHANNEL = "channel";
constexpr auto* AP_PROPERTIES_KEY_AUTO_REMOVE = "autoRemovePropertiesFile";

static bool ends_with(const char* text, const char* suffix) {
    size_t text_length = strlen(text);
    size_t suffix_length = strlen(suffix);
    return text_length >= suffix_length && strcmp(text + text_length - suffix_length, suffix) == 0;
}

struct ApFile {
    WifiApSettings settings;
    bool auto_remove;
};

static bool read_ap_file(const char* path, ApFile& out) {
    PropertiesFile* file = properties_file_open(path);
    if (file == nullptr) {
        LOG_E(TAG, "Failed to load AP properties at %s", path);
        return false;
    }

    out = {
        .settings = {
            .ssid = {},
            .password = {},
            .auto_connect = true,
            .channel = 0,
        },
        .auto_remove = false,
    };
    WifiApSettings& settings = out.settings;
    char value[16];
    bool valid = properties_file_get(file, AP_PROPERTIES_KEY_SSID, settings.ssid, sizeof(settings.ssid)) == ERROR_NONE;
    if (valid) {
        // A missing password means an open network
        if (properties_file_get(file, AP_PROPERTIES_KEY_PASSWORD, settings.password, sizeof(settings.password)) == ERROR_BUFFER_OVERFLOW) {
            valid = false;
        }
        if (properties_file_get(file, AP_PROPERTIES_KEY_AUTO_CONNECT, value, sizeof(value)) == ERROR_NONE) {
            settings.auto_connect = strcmp(value, "true") == 0;
        }
        if (properties_file_get(file, AP_PROPERTIES_KEY_CHANNEL, value, sizeof(value)) == ERROR_NONE) {
            settings.channel = static_cast<int32_t>(strtol(value, nullptr, 10));
        }
        if (properties_file_get(file, AP_PROPERTIES_KEY_AUTO_REMOVE, value, sizeof(value)) == ERROR_NONE) {
            out.auto_remove = strcmp(value, "true") == 0;
        }
    }
    properties_file_close(file);

    if (!valid) {
        LOG_E(TAG, "%s is missing a valid ssid or has an invalid password", path);
    }
    return valid;
}

static void import_ap(const char* path) {
    ApFile file;
    bool valid = false;
    wifi_run_on_file_task([&] { valid = read_ap_file(path, file); });
    if (!valid) {
        return;
    }

    if (!wifi_settings_contains(file.settings.ssid)) {
        if (wifi_settings_save(&file.settings) != ERROR_NONE) {
            LOG_E(TAG, "Failed to save settings for %s", file.settings.ssid);
        } else {
            LOG_I(TAG, "Imported %s from %s", file.settings.ssid, path);
        }
    }

    if (file.auto_remove) {
        bool removed = false;
        wifi_run_on_file_task([&] { removed = remove(path) == 0; });
        if (removed) {
            LOG_I(TAG, "Auto-removed %s", path);
        } else {
            LOG_E(TAG, "Failed to auto-remove %s", path);
        }
    }
}

extern "C" {

static void find_files(tt::std::vector<tt::std::string>& paths) {
    char provisioning_path[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(provisioning_path, sizeof(provisioning_path)) != ERROR_NONE) {
        LOG_I(TAG, "Skip provisioning: no data path");
        return;
    }

    size_t length = strlen(provisioning_path);
    int written = snprintf(provisioning_path + length, sizeof(provisioning_path) - length, "/provisioning");
    if (written < 0 || static_cast<size_t>(written) >= sizeof(provisioning_path) - length) {
        return;
    }

    DIR* dir = opendir(provisioning_path);
    if (dir == nullptr) {
        LOG_I(TAG, "Skip provisioning: no files at %s", provisioning_path);
        return;
    }

    dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (!ends_with(entry->d_name, AP_FILE_SUFFIX)) {
            continue;
        }

        char file_path[FILE_MAX_PATH_STRING_LENGTH];
        written = snprintf(file_path, sizeof(file_path), "%s/%s", provisioning_path, entry->d_name);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(file_path)) {
            continue;
        }

        struct stat file_stat {};
        if (stat(file_path, &file_stat) == 0 && S_ISREG(file_stat.st_mode)) {
            paths.push_back(file_path);
        }
    }
    closedir(dir);

    if (paths.empty()) {
        LOG_W(TAG, "No AP files found at %s", provisioning_path);
    }
}

void wifi_provisioning_import(void) {
    tt::std::vector<tt::std::string> paths;
    if (!wifi_run_on_file_task([&] { find_files(paths); })) {
        LOG_E(TAG, "Failed to run the provisioning import");
    }
    // Every step is a file operation of its own, as the stack of the file operations task is too small for all of them together
    for (const auto& path : paths) {
        import_ap(path.c_str());
    }
}

}
