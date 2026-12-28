// SPDX-License-Identifier: Apache-2.0
#include <wifi/wifi_settings.h>
#include <wifi/private/wifi_service.h>

#include <crypt/crypt.h>
#include <service/paths.h>

#include <tactility/Memory.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/filesystem/file.h>
#include <tactility/log.h>
#include <tactility/paths.h>
#include <tactility/properties_file.h>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <dirent.h>
#include <sys/stat.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

constexpr auto* TAG = "wifi_settings";

// The name of an access point file has the SSID in hexadecimal, as an SSID can contain any byte and FAT ignores case
constexpr auto* AP_FILE_PREFIX = "ap-";
constexpr auto* AP_FILE_SUFFIX = ".properties";
// Files that have the SSID itself as name. They are converted when they are found.
constexpr auto* LEGACY_AP_FILE_SUFFIX = ".ap.properties";
constexpr auto* AP_PROPERTIES_KEY_SSID = "ssid";
constexpr auto* AP_PROPERTIES_KEY_PASSWORD = "password";
constexpr auto* AP_PROPERTIES_KEY_AUTO_CONNECT = "autoConnect";
constexpr auto* AP_PROPERTIES_KEY_CHANNEL = "channel";

constexpr auto* SETTINGS_FILE_NAME = "settings.properties";
constexpr auto* SETTINGS_KEY_ENABLE_ON_BOOT = "enableOnBoot";

constexpr size_t CRYPT_BLOCK_SIZE = 16;
// The password is padded to a multiple of the block size before encryption
constexpr size_t ENCRYPTED_PASSWORD_LIMIT = ((WIFI_SETTINGS_PASSWORD_LIMIT + CRYPT_BLOCK_SIZE - 1) / CRYPT_BLOCK_SIZE) * CRYPT_BLOCK_SIZE;
constexpr size_t ENCRYPTED_PASSWORD_HEX_LIMIT = ENCRYPTED_PASSWORD_LIMIT * 2;

static bool enable_on_boot_cached = false;
static bool enable_on_boot = false;

static std::atomic<uint32_t> access_points_revision {0};
static std::atomic<bool> legacy_files_converted {false};
constexpr uint32_t CONVERSION_FAILURE_LIMIT = 10;
/** Guarded by settings_mutex() */
static uint32_t conversion_failures = 0;

// Guards the access point files
static Mutex* settings_mutex() {
    static Mutex* mutex = [] {
        static Mutex instance;
        mutex_construct(&instance);
        return &instance;
    }();
    return mutex;
}

error_t wifi_ensure_directory_exists(const char* path) {
    char buffer[FILE_MAX_PATH_STRING_LENGTH];
    if (strlen(path) >= sizeof(buffer)) {
        return ERROR_BUFFER_OVERFLOW;
    }
    strcpy(buffer, path);

    for (char* p = buffer + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buffer, 0755) != 0 && errno != EEXIST) {
                return ERROR_RESOURCE;
            }
            *p = '/';
        }
    }
    if (mkdir(buffer, 0755) != 0 && errno != EEXIST) {
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

bool wifi_run_file_operation(file_ops_work_fn_t work, void* context) {
    if (file_ops_is_worker()) {
        work(context);
        return true;
    }
    TaskEventGroup group {};
    task_event_group_construct(&group);
    FileOpsSubscription subscription {};
    bool completed = false;
    file_ops_tag(&subscription, "wifi_settings");
    if (file_ops_subscribe(&subscription, &group) == ERROR_NONE) {
        if (file_ops_queue(work, context, &subscription) == ERROR_NONE) {
            completed = file_ops_await(&subscription, portMAX_DELAY) == ERROR_NONE;
        }
        file_ops_unsubscribe(&subscription);
    }
    task_event_group_destruct(&group);
    return completed;
}

static error_t get_ap_file_path(const char* ssid, char* out_path, size_t out_path_size) {
    const size_t ssid_length = strlen(ssid);
    if (ssid_length == 0 || ssid_length > WIFI_SETTINGS_SSID_LIMIT) {
        return ERROR_INVALID_ARGUMENT;
    }
    char ssid_hex[WIFI_SETTINGS_SSID_LIMIT * 2 + 1];
    for (size_t i = 0; i < ssid_length; i++) {
        snprintf(&ssid_hex[i * 2], 3, "%02x", static_cast<uint8_t>(ssid[i]));
    }

    error_t error = service_paths_get_user_data_directory(WIFI_SERVICE_ID, out_path, out_path_size);
    if (error != ERROR_NONE) {
        return error;
    }
    const size_t directory_length = strlen(out_path);
    const size_t remaining_size = out_path_size - directory_length;
    int written = snprintf(out_path + directory_length, remaining_size, "/%s%s%s", AP_FILE_PREFIX, ssid_hex, AP_FILE_SUFFIX);
    if (written < 0 || static_cast<size_t>(written) >= remaining_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    return ERROR_NONE;
}

static int hex_digit_value(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

/** @return false when it isn't the name of an access point file */
static bool get_ssid_from_file_name(const char* name, char out_ssid[WIFI_SETTINGS_SSID_LIMIT + 1]) {
    const size_t name_length = strlen(name);
    const size_t prefix_length = strlen(AP_FILE_PREFIX);
    const size_t suffix_length = strlen(AP_FILE_SUFFIX);
    if (name_length <= prefix_length + suffix_length ||
        strncmp(name, AP_FILE_PREFIX, prefix_length) != 0 ||
        strcmp(name + name_length - suffix_length, AP_FILE_SUFFIX) != 0) {
        return false;
    }

    const char* hex = name + prefix_length;
    const size_t hex_length = name_length - prefix_length - suffix_length;
    if (hex_length % 2 != 0 || hex_length / 2 > WIFI_SETTINGS_SSID_LIMIT) {
        return false;
    }
    for (size_t i = 0; i < hex_length / 2; i++) {
        const int high = hex_digit_value(hex[i * 2]);
        const int low = hex_digit_value(hex[i * 2 + 1]);
        if (high < 0 || low < 0 || (high == 0 && low == 0)) {
            return false;
        }
        out_ssid[i] = static_cast<char>((high << 4) | low);
    }
    out_ssid[hex_length / 2] = '\0';
    return true;
}

/** @return the length of the SSID in the name of a legacy file, or 0 when it isn't one */
static size_t get_legacy_ssid_length(const char* name) {
    const size_t name_length = strlen(name);
    const size_t suffix_length = strlen(LEGACY_AP_FILE_SUFFIX);
    if (name_length <= suffix_length || strcmp(name + name_length - suffix_length, LEGACY_AP_FILE_SUFFIX) != 0) {
        return 0;
    }
    return name_length - suffix_length;
}

/** The value without the spaces around it is equal to the trimmed text */
static bool equals_when_trimmed(const char* value, size_t length, const char* trimmed) {
    while (length > 0 && isspace(static_cast<unsigned char>(value[0])) != 0) {
        value++;
        length--;
    }
    while (length > 0 && isspace(static_cast<unsigned char>(value[length - 1])) != 0) {
        length--;
    }
    return strlen(trimmed) == length && memcmp(value, trimmed, length) == 0;
}

/** @return false when the file has no valid SSID */
static bool get_legacy_ssid(PropertiesFile* file, const char* name, char out_ssid[WIFI_SETTINGS_SSID_LIMIT + 1]) {
    if (properties_file_get(file, AP_PROPERTIES_KEY_SSID, out_ssid, WIFI_SETTINGS_SSID_LIMIT + 1) != ERROR_NONE) {
        return false;
    }
    // Properties lose the spaces around their value, while the file name has them
    const size_t length = get_legacy_ssid_length(name);
    if (length <= WIFI_SETTINGS_SSID_LIMIT && equals_when_trimmed(name, length, out_ssid)) {
        memcpy(out_ssid, name, length);
        out_ssid[length] = '\0';
    }
    return true;
}

/** The buffers of a conversion, which are too large for the stack of the file operations task */
struct ConversionBuffers {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    char legacy_path[FILE_MAX_PATH_STRING_LENGTH];
    char path[FILE_MAX_PATH_STRING_LENGTH];
    char value[ENCRYPTED_PASSWORD_HEX_LIMIT + 1];
};

/** Requires settings_mutex(). Returns false when it can succeed later. */
static bool convert_legacy_file(ConversionBuffers& buffers, const char* name) {
    char* legacy_path = buffers.legacy_path;
    char* path = buffers.path;
    int written = snprintf(legacy_path, sizeof(buffers.legacy_path), "%s/%s", buffers.directory, name);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(buffers.legacy_path)) {
        return true;
    }

    PropertiesFile* legacy = properties_file_open(legacy_path);
    if (legacy == nullptr) {
        LOG_E(TAG, "Failed to load properties from %s", legacy_path);
        return false;
    }

    char ssid[WIFI_SETTINGS_SSID_LIMIT + 1];
    if (!get_legacy_ssid(legacy, name, ssid)) {
        LOG_E(TAG, "File does not contain a valid SSID: %s", legacy_path);
        properties_file_discard(legacy);
        return true;
    }
    if (get_ap_file_path(ssid, path, sizeof(buffers.path)) != ERROR_NONE) {
        properties_file_discard(legacy);
        return true;
    }

    error_t error = ERROR_NONE;
    if (!properties_file_exists(path)) {
        PropertiesFile* file = properties_file_open(path);
        if (file != nullptr) {
            // The password stays encrypted, as its encryption only depends on the SSID
            for (const char* key : { AP_PROPERTIES_KEY_PASSWORD, AP_PROPERTIES_KEY_AUTO_CONNECT, AP_PROPERTIES_KEY_CHANNEL }) {
                const error_t get_error = properties_file_get(legacy, key, buffers.value, sizeof(buffers.value));
                if (get_error == ERROR_NONE) {
                    properties_file_set(file, key, buffers.value);
                } else if (get_error != ERROR_NOT_FOUND) {
                    error = get_error;
                }
            }
            if (error == ERROR_NONE) {
                error = properties_file_close(file);
            } else {
                properties_file_discard(file);
            }
        } else {
            error = ERROR_RESOURCE;
        }
    }
    properties_file_discard(legacy);

    if (error == ERROR_NONE) {
        error = file_replace_remove(legacy_path);
    }
    if (error == ERROR_NONE) {
        LOG_I(TAG, "Converted %s", legacy_path);
    } else {
        LOG_E(TAG, "Failed to convert %s (%s)", legacy_path, error_to_string(error));
    }
    return error == ERROR_NONE;
}

/** Requires settings_mutex(). Returns false when the directory can't be read. */
static bool find_legacy_files(const char* directory, tt::std::vector<tt::std::string>& names) {
    file_replace_recover_directory(directory);
    DIR* dir = opendir(directory);
    if (dir == nullptr) {
        return false;
    }
    dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (get_legacy_ssid_length(entry->d_name) > 0) {
            names.push_back(entry->d_name);
        }
    }
    closedir(dir);
    return true;
}

/**
 * Removes the files of a network that couldn't be converted, as they would bring it back. Requires settings_mutex().
 * @retval ERROR_NOT_FOUND when there is none
 */
static error_t remove_legacy_files(ConversionBuffers& buffers, const char* ssid) {
    tt::std::vector<tt::std::string> names;
    if (!find_legacy_files(buffers.directory, names)) {
        return ERROR_NOT_FOUND;
    }
    error_t result = ERROR_NOT_FOUND;
    for (const auto& name : names) {
        const int written = snprintf(buffers.legacy_path, sizeof(buffers.legacy_path), "%s/%s", buffers.directory, name.c_str());
        if (written < 0 || static_cast<size_t>(written) >= sizeof(buffers.legacy_path)) {
            continue;
        }
        PropertiesFile* file = properties_file_open(buffers.legacy_path);
        if (file == nullptr) {
            // It can be the one of this network
            return ERROR_RESOURCE;
        }
        char file_ssid[WIFI_SETTINGS_SSID_LIMIT + 1];
        const bool is_match = get_legacy_ssid(file, name.c_str(), file_ssid) && strcmp(file_ssid, ssid) == 0;
        properties_file_discard(file);
        if (is_match) {
            result = file_replace_remove(buffers.legacy_path);
            if (result != ERROR_NONE) {
                return result;
            }
            access_points_revision++;
        }
    }
    return result;
}

/** Requires settings_mutex(). Returns false when a file can be converted later. */
static bool convert_legacy_files_in_directory(ConversionBuffers& buffers) {
    tt::std::vector<tt::std::string> names;
    if (!find_legacy_files(buffers.directory, names)) {
        return false;
    }
    bool success = true;
    for (const auto& name : names) {
        success &= convert_legacy_file(buffers, name.c_str());
    }
    // Every settings function tries again, so a file that keeps failing isn't tried forever
    return success || ++conversion_failures >= CONVERSION_FAILURE_LIMIT;
}

/**
 * Converts the files that have the SSID itself as name, once per boot.
 * Call it before a file operation instead of in one, as it uses much of the stack of the file operations task.
 */
static void convert_legacy_files() {
    if (legacy_files_converted.load()) {
        return;
    }
    wifi_run_on_file_task([] {
        auto* buffers = tt::newObject<ConversionBuffers>();
        if (buffers == nullptr) {
            LOG_E(TAG, "Out of memory");
            return;
        }
        mutex_lock(settings_mutex());
        if (!legacy_files_converted.load() &&
            service_paths_get_user_data_directory(WIFI_SERVICE_ID, buffers->directory, sizeof(buffers->directory)) == ERROR_NONE) {
            legacy_files_converted = convert_legacy_files_in_directory(*buffers);
        }
        mutex_unlock(settings_mutex());
        tt::deleteObject(buffers);
    });
}

// The IV is derived from the SSID rather than the password/ciphertext, because the SSID is the one
// value that's known and identical at both encrypt time (save) and decrypt time (load).
static bool encrypt_password(const char* ssid, const char* password, char out_hex[ENCRYPTED_PASSWORD_HEX_LIMIT + 1]) {
    const size_t length = strlen(password);
    const size_t encrypted_length = ((length + CRYPT_BLOCK_SIZE - 1) / CRYPT_BLOCK_SIZE) * CRYPT_BLOCK_SIZE;

    uint8_t padded_password[ENCRYPTED_PASSWORD_LIMIT] = {};
    memcpy(padded_password, password, length);

    uint8_t encrypted[ENCRYPTED_PASSWORD_LIMIT];
    uint8_t iv[16];
    crypt_get_iv(ssid, strlen(ssid), iv);
    if (crypt_encrypt(iv, padded_password, encrypted, encrypted_length) != 0) {
        LOG_E(TAG, "Failed to encrypt");
        return false;
    }

    for (size_t i = 0; i < encrypted_length; i++) {
        snprintf(&out_hex[i * 2], 3, "%02x", encrypted[i]);
    }
    out_hex[encrypted_length * 2] = '\0';
    return true;
}

static bool decrypt_password(const char* ssid, const char* hex, char out_password[WIFI_SETTINGS_PASSWORD_LIMIT + 1]) {
    const size_t hex_length = strlen(hex);
    if (hex_length % 2 != 0 || hex_length > ENCRYPTED_PASSWORD_HEX_LIMIT) {
        LOG_E(TAG, "Invalid encrypted password length");
        return false;
    }

    const size_t encrypted_length = hex_length / 2;
    uint8_t encrypted[ENCRYPTED_PASSWORD_LIMIT];
    char byte_hex[3] = {};
    for (size_t i = 0; i < encrypted_length; i++) {
        byte_hex[0] = hex[i * 2];
        byte_hex[1] = hex[i * 2 + 1];
        encrypted[i] = static_cast<uint8_t>(strtoul(byte_hex, nullptr, 16));
    }

    uint8_t iv[16];
    crypt_get_iv(ssid, strlen(ssid), iv);

    // Space for the null terminator
    uint8_t decrypted[ENCRYPTED_PASSWORD_LIMIT + 1] = {};
    int result = crypt_decrypt(iv, encrypted, decrypted, encrypted_length);
    if (result != 0) {
        LOG_E(TAG, "Failed to decrypt credentials for \"%s\": %d", ssid, result);
        return false;
    }

    strncpy(out_password, reinterpret_cast<char*>(decrypted), WIFI_SETTINGS_PASSWORD_LIMIT);
    out_password[WIFI_SETTINGS_PASSWORD_LIMIT] = '\0';
    return true;
}

extern "C" {

static bool contains_unlocked(const char* ssid) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    return get_ap_file_path(ssid, path, sizeof(path)) == ERROR_NONE && properties_file_exists(path);
}

static error_t load_unlocked(const char* ssid, WifiApSettings* settings) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = get_ap_file_path(ssid, path, sizeof(path));
    if (error != ERROR_NONE) {
        return error;
    }
    if (!properties_file_exists(path)) {
        return ERROR_NOT_FOUND;
    }

    PropertiesFile* file = properties_file_open(path);
    if (file == nullptr) {
        LOG_E(TAG, "Failed to load properties from %s", path);
        return ERROR_RESOURCE;
    }

    WifiApSettings loaded = {
        .ssid = {},
        .password = {},
        .auto_connect = true,
        .channel = 0
    };
    char value[ENCRYPTED_PASSWORD_HEX_LIMIT + 1];
    error = ERROR_NONE;

    strcpy(loaded.ssid, ssid);
    if (properties_file_get(file, AP_PROPERTIES_KEY_PASSWORD, value, sizeof(value)) == ERROR_NONE &&
        value[0] != '\0' &&
        !decrypt_password(ssid, value, loaded.password)) {
        LOG_E(TAG, "Failed to decrypt password from %s", path);
        error = ERROR_RESOURCE;
    } else {
        if (properties_file_get(file, AP_PROPERTIES_KEY_AUTO_CONNECT, value, sizeof(value)) == ERROR_NONE) {
            loaded.auto_connect = strcmp(value, "true") == 0;
        }
        if (properties_file_get(file, AP_PROPERTIES_KEY_CHANNEL, value, sizeof(value)) == ERROR_NONE) {
            loaded.channel = static_cast<int32_t>(strtol(value, nullptr, 10));
        }
    }

    properties_file_close(file);

    if (error == ERROR_NONE) {
        *settings = loaded;
    }
    return error;
}

static error_t save_unlocked(const WifiApSettings* settings) {
    if (settings->ssid[0] == '\0') {
        return ERROR_INVALID_ARGUMENT;
    }

    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (get_ap_file_path(settings->ssid, path, sizeof(path)) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }

    // Cut off at the file name instead of using a second buffer, as saving uses most of the stack of the file operations task
    char* file_name_separator = strrchr(path, '/');
    *file_name_separator = '\0';
    if (wifi_ensure_directory_exists(path) != ERROR_NONE) {
        LOG_E(TAG, "Failed to create %s", path);
        return ERROR_RESOURCE;
    }
    *file_name_separator = '/';

    char password_encrypted[ENCRYPTED_PASSWORD_HEX_LIMIT + 1] = {};
    if (settings->password[0] != '\0' && !encrypt_password(settings->ssid, settings->password, password_encrypted)) {
        return ERROR_RESOURCE;
    }

    PropertiesFile* file = properties_file_open(path);
    if (file == nullptr) {
        LOG_E(TAG, "Failed to open %s", path);
        return ERROR_RESOURCE;
    }

    char channel[12];
    snprintf(channel, sizeof(channel), "%ld", static_cast<long>(settings->channel));

    properties_file_set(file, AP_PROPERTIES_KEY_PASSWORD, password_encrypted);
    properties_file_set(file, AP_PROPERTIES_KEY_AUTO_CONNECT, settings->auto_connect ? "true" : "false");
    properties_file_set(file, AP_PROPERTIES_KEY_CHANNEL, channel);

    access_points_revision++;
    return properties_file_close(file);
}

static error_t remove_unlocked(const char* ssid) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = get_ap_file_path(ssid, path, sizeof(path));
    if (error != ERROR_NONE) {
        return error;
    }
    if (!properties_file_exists(path)) {
        return ERROR_NOT_FOUND;
    }
    access_points_revision++;
    return file_replace_remove(path);
}

struct SsidEntry {
    char ssid[WIFI_SETTINGS_SSID_LIMIT + 1];
};

void wifi_settings_for_each(void* context, bool (*on_ssid)(const char* ssid, void* context)) {
    // Collected on the file operations task, so on_ssid runs on the caller's task and can call other wifi_settings_* functions
    convert_legacy_files();
    tt::std::vector<SsidEntry> ssids;
    wifi_run_on_file_task([&ssids] {
        char directory[FILE_MAX_PATH_STRING_LENGTH];
        if (service_paths_get_user_data_directory(WIFI_SERVICE_ID, directory, sizeof(directory)) != ERROR_NONE) {
            return;
        }

        mutex_lock(settings_mutex());
        file_replace_recover_directory(directory);
        mutex_unlock(settings_mutex());

        DIR* dir = opendir(directory);
        if (dir == nullptr) {
            return; // No settings saved yet
        }

        dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            SsidEntry ssid {};
            if (get_ssid_from_file_name(entry->d_name, ssid.ssid)) {
                ssids.push_back(ssid);
            }
        }
        closedir(dir);
    });

    for (const auto& entry : ssids) {
        if (!on_ssid(entry.ssid, context)) {
            break;
        }
    }
}

uint32_t wifi_settings_get_access_points_revision(void) {
    return access_points_revision.load();
}

bool wifi_settings_contains(const char* ssid) {
    convert_legacy_files();
    bool result = false;
    wifi_run_on_file_task([&] {
        mutex_lock(settings_mutex());
        result = contains_unlocked(ssid);
        mutex_unlock(settings_mutex());
    });
    return result;
}

error_t wifi_settings_load(const char* ssid, WifiApSettings* settings) {
    convert_legacy_files();
    error_t error = ERROR_RESOURCE;
    wifi_run_on_file_task([&] {
        mutex_lock(settings_mutex());
        error = load_unlocked(ssid, settings);
        mutex_unlock(settings_mutex());
    });
    return error;
}

error_t wifi_settings_save(const WifiApSettings* settings) {
    convert_legacy_files();
    error_t error = ERROR_RESOURCE;
    wifi_run_on_file_task([&] {
        mutex_lock(settings_mutex());
        error = save_unlocked(settings);
        mutex_unlock(settings_mutex());
    });
    return error;
}

error_t wifi_settings_set_auto_connect(const char* ssid, bool auto_connect) {
    convert_legacy_files();
    error_t error = ERROR_RESOURCE;
    wifi_run_on_file_task([&] {
        mutex_lock(settings_mutex());
        WifiApSettings settings;
        error = load_unlocked(ssid, &settings);
        if (error == ERROR_NONE) {
            settings.auto_connect = auto_connect;
            error = save_unlocked(&settings);
        }
        mutex_unlock(settings_mutex());
    });
    return error;
}

error_t wifi_settings_remove(const char* ssid) {
    convert_legacy_files();
    // First, so an interruption doesn't leave only the file that would be converted again
    error_t legacy_error = ERROR_RESOURCE;
    wifi_run_on_file_task([&] {
        auto* buffers = tt::newObject<ConversionBuffers>();
        if (buffers == nullptr) {
            legacy_error = ERROR_OUT_OF_MEMORY;
            return;
        }
        mutex_lock(settings_mutex());
        legacy_error = service_paths_get_user_data_directory(WIFI_SERVICE_ID, buffers->directory, sizeof(buffers->directory));
        if (legacy_error == ERROR_NONE) {
            legacy_error = remove_legacy_files(*buffers, ssid);
        }
        mutex_unlock(settings_mutex());
        tt::deleteObject(buffers);
    });
    if (legacy_error != ERROR_NONE && legacy_error != ERROR_NOT_FOUND) {
        return legacy_error;
    }

    error_t error = ERROR_RESOURCE;
    wifi_run_on_file_task([&] {
        mutex_lock(settings_mutex());
        error = remove_unlocked(ssid);
        mutex_unlock(settings_mutex());
    });
    return error == ERROR_NOT_FOUND ? legacy_error : error;
}

error_t wifi_settings_set_enable(bool enable) {
    enable_on_boot = enable;
    enable_on_boot_cached = true;

    error_t error = ERROR_RESOURCE;
    wifi_run_on_file_task([&] {
        char directory[FILE_MAX_PATH_STRING_LENGTH];
        char path[FILE_MAX_PATH_STRING_LENGTH];
        if (service_paths_get_user_data_directory(WIFI_SERVICE_ID, directory, sizeof(directory)) != ERROR_NONE ||
            service_paths_get_user_data_path(WIFI_SERVICE_ID, SETTINGS_FILE_NAME, path, sizeof(path)) != ERROR_NONE) {
            return;
        }

        if (wifi_ensure_directory_exists(directory) != ERROR_NONE) {
            LOG_E(TAG, "Failed to create %s", directory);
            return;
        }

        PropertiesFile* file = properties_file_open(path);
        if (file == nullptr) {
            LOG_E(TAG, "Failed to open %s", path);
            return;
        }
        properties_file_set(file, SETTINGS_KEY_ENABLE_ON_BOOT, enable ? "true" : "false");
        error = properties_file_close(file);
    });
    return error;
}

bool wifi_settings_get_enable(void) {
    if (enable_on_boot_cached) {
        return enable_on_boot;
    }

    wifi_run_on_file_task([] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        if (service_paths_get_user_data_path(WIFI_SERVICE_ID, SETTINGS_FILE_NAME, path, sizeof(path)) != ERROR_NONE || !properties_file_exists(path)) {
            return;
        }

        PropertiesFile* file = properties_file_open(path);
        if (file == nullptr) {
            LOG_I(TAG, "Failed to load settings, using defaults");
            return;
        }

        char value[8];
        if (properties_file_get(file, SETTINGS_KEY_ENABLE_ON_BOOT, value, sizeof(value)) == ERROR_NONE) {
            enable_on_boot = strcmp(value, "true") == 0;
            enable_on_boot_cached = true;
        } else {
            LOG_I(TAG, "Failed to load settings, using defaults");
        }
        properties_file_close(file);
    });
    return enable_on_boot;
}

}
