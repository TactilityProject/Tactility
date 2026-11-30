// SPDX-License-Identifier: Apache-2.0
#include <audio/audio.h>

#include <service/paths.h>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/device_listener.h>
#include <tactility/drivers/audio_stream.h>
#include <tactility/file_ops.h>
#include <tactility/filesystem/directory.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/paths.h>
#include <tactility/properties_file.h>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr auto* TAG = "audio";
constexpr auto* SERVICE_ID = "tactility.audio";
constexpr auto* SETTINGS_FILE_NAME = "settings.properties";

constexpr auto* KEY_SWITCH_TO_NEW_DEVICES = "switchToNewDevices";
constexpr auto* KEY_INPUT_DEFAULT = "input.default";
constexpr auto* KEY_OUTPUT_DEFAULT = "output.default";
constexpr auto* KEY_INPUT_ENABLED = "input.enabled";
constexpr auto* KEY_OUTPUT_ENABLED = "output.enabled";
// Device keys are "device.<name><suffix>", as a name can contain dots
constexpr auto* DEVICE_PREFIX = "device.";
constexpr auto* SUFFIX_INPUT_VOLUME = ".input.volume";
constexpr auto* SUFFIX_INPUT_MUTED = ".input.muted";
constexpr auto* SUFFIX_OUTPUT_VOLUME = ".output.volume";
constexpr auto* SUFFIX_OUTPUT_MUTED = ".output.muted";

constexpr AudioDeviceSettings DEFAULT_INPUT_SETTINGS = { .volume = 90.0f, .muted = false };
constexpr AudioDeviceSettings DEFAULT_OUTPUT_SETTINGS = { .volume = 50.0f, .muted = false };

struct DeviceEntry {
    tt::std::string name;
    AudioDeviceSettings input = DEFAULT_INPUT_SETTINGS;
    AudioDeviceSettings output = DEFAULT_OUTPUT_SETTINGS;
};

struct Settings {
    bool switchToNewDevices = true;
    tt::std::string defaultInput;
    tt::std::string defaultOutput;
    bool inputEnabled = true;
    bool outputEnabled = true;
    tt::std::vector<DeviceEntry> devices;
};

struct State {
    Mutex mutex {};
    bool loaded = false;
    bool saveQueued = false;
    Settings settings;
};

State& state() {
    static State* instance = [] {
        auto* result = tt::newObject<State>();
        check(result != nullptr);
        mutex_construct(&result->mutex);
        return result;
    }();
    return *instance;
}

bool isInput(AudioCodecDirection direction) {
    return direction == AUDIO_CODEC_DIR_INPUT;
}

// region Settings file

bool endsWith(const char* text, size_t length, const char* suffix, size_t& outPrefixLength) {
    const size_t suffixLength = strlen(suffix);
    if (length <= suffixLength || strcmp(text + length - suffixLength, suffix) != 0) {
        return false;
    }
    outPrefixLength = length - suffixLength;
    return true;
}

DeviceEntry& findOrAddDevice(Settings& settings, const char* name, size_t nameLength) {
    for (auto& entry : settings.devices) {
        if (entry.name.size() == nameLength && strncmp(entry.name.c_str(), name, nameLength) == 0) {
            return entry;
        }
    }
    settings.devices.push_back({ .name = tt::std::string(name, nameLength) });
    return settings.devices.back();
}

float toVolume(const char* value) {
    return std::clamp(strtof(value, nullptr), 0.0f, 100.0f);
}

bool toBool(const char* value) {
    return strcmp(value, "true") == 0;
}

void readProperty(const char* key, const char* value, void* context) {
    auto& settings = *static_cast<Settings*>(context);
    if (strcmp(key, KEY_SWITCH_TO_NEW_DEVICES) == 0) {
        settings.switchToNewDevices = toBool(value);
    } else if (strcmp(key, KEY_INPUT_DEFAULT) == 0) {
        settings.defaultInput = value;
    } else if (strcmp(key, KEY_OUTPUT_DEFAULT) == 0) {
        settings.defaultOutput = value;
    } else if (strcmp(key, KEY_INPUT_ENABLED) == 0) {
        settings.inputEnabled = toBool(value);
    } else if (strcmp(key, KEY_OUTPUT_ENABLED) == 0) {
        settings.outputEnabled = toBool(value);
    } else if (strncmp(key, DEVICE_PREFIX, strlen(DEVICE_PREFIX)) == 0) {
        const char* name = key + strlen(DEVICE_PREFIX);
        const size_t length = strlen(name);
        size_t nameLength = 0;
        if (endsWith(name, length, SUFFIX_INPUT_VOLUME, nameLength)) {
            findOrAddDevice(settings, name, nameLength).input.volume = toVolume(value);
        } else if (endsWith(name, length, SUFFIX_INPUT_MUTED, nameLength)) {
            findOrAddDevice(settings, name, nameLength).input.muted = toBool(value);
        } else if (endsWith(name, length, SUFFIX_OUTPUT_VOLUME, nameLength)) {
            findOrAddDevice(settings, name, nameLength).output.volume = toVolume(value);
        } else if (endsWith(name, length, SUFFIX_OUTPUT_MUTED, nameLength)) {
            findOrAddDevice(settings, name, nameLength).output.muted = toBool(value);
        }
    }
}

/** File operation */
void loadSettings(void* context) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (service_paths_get_user_data_path(SERVICE_ID, SETTINGS_FILE_NAME, path, sizeof(path)) != ERROR_NONE) {
        return;
    }
    PropertiesFile* file = properties_file_open(path);
    if (file == nullptr) {
        LOG_E(TAG, "Failed to read %s", path);
        return;
    }
    properties_file_for_each(file, readProperty, context);
    properties_file_discard(file);
}

void setDeviceProperty(PropertiesFile* file, const tt::std::string& name, const char* suffix, const char* value) {
    tt::std::string key = DEVICE_PREFIX;
    key += name;
    key += suffix;
    properties_file_set(file, key.c_str(), value);
}

void setVolumeProperty(PropertiesFile* file, const tt::std::string& name, const char* suffix, float volume) {
    char value[16];
    snprintf(value, sizeof(value), "%.1f", static_cast<double>(volume));
    setDeviceProperty(file, name, suffix, value);
}

/** File operation: saves the settings as they are when it runs */
void saveSettings(void*) {
    auto& current = state();
    mutex_lock(&current.mutex);
    current.saveQueued = false;
    const Settings settings = current.settings;
    mutex_unlock(&current.mutex);

    char directory[FILE_MAX_PATH_STRING_LENGTH];
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (service_paths_get_user_data_directory(SERVICE_ID, directory, sizeof(directory)) != ERROR_NONE ||
        service_paths_get_user_data_path(SERVICE_ID, SETTINGS_FILE_NAME, path, sizeof(path)) != ERROR_NONE) {
        LOG_E(TAG, "Settings path not found");
        return;
    }
    const error_t made = directory_make(directory, true);
    if (made != ERROR_NONE && made != ERROR_ALREADY_EXISTS) {
        LOG_E(TAG, "Failed to create %s", directory);
        return;
    }
    PropertiesFile* file = properties_file_open(path);
    if (file == nullptr) {
        LOG_E(TAG, "Failed to open %s", path);
        return;
    }
    properties_file_set(file, KEY_SWITCH_TO_NEW_DEVICES, settings.switchToNewDevices ? "true" : "false");
    properties_file_set(file, KEY_INPUT_DEFAULT, settings.defaultInput.c_str());
    properties_file_set(file, KEY_OUTPUT_DEFAULT, settings.defaultOutput.c_str());
    properties_file_set(file, KEY_INPUT_ENABLED, settings.inputEnabled ? "true" : "false");
    properties_file_set(file, KEY_OUTPUT_ENABLED, settings.outputEnabled ? "true" : "false");
    for (const auto& entry : settings.devices) {
        setVolumeProperty(file, entry.name, SUFFIX_INPUT_VOLUME, entry.input.volume);
        setDeviceProperty(file, entry.name, SUFFIX_INPUT_MUTED, entry.input.muted ? "true" : "false");
        setVolumeProperty(file, entry.name, SUFFIX_OUTPUT_VOLUME, entry.output.volume);
        setDeviceProperty(file, entry.name, SUFFIX_OUTPUT_MUTED, entry.output.muted ? "true" : "false");
    }
    if (properties_file_close(file) != ERROR_NONE) {
        LOG_E(TAG, "Failed to save %s", path);
    }
}

/** Runs @a work on the file operations task and waits for it */
void runFileOperation(file_ops_work_fn_t work, void* context) {
    if (file_ops_is_worker()) {
        work(context);
        return;
    }
    TaskEventGroup group {};
    task_event_group_construct(&group);
    FileOpsSubscription subscription {};
    file_ops_tag(&subscription, "audio");
    if (file_ops_subscribe(&subscription, &group) == ERROR_NONE) {
        if (file_ops_queue(work, context, &subscription) == ERROR_NONE) {
            file_ops_await(&subscription, portMAX_DELAY);
        }
        file_ops_unsubscribe(&subscription);
    }
    task_event_group_destruct(&group);
}

/** Locks the state, after the settings were loaded */
State& lockLoaded() {
    auto& current = state();
    mutex_lock(&current.mutex);
    if (current.loaded) {
        return current;
    }
    mutex_unlock(&current.mutex);
    // Loaded without the lock, as the file operations task can wait for it in saveSettings()
    auto* loaded = tt::newObject<Settings>();
    check(loaded != nullptr);
    runFileOperation(loadSettings, loaded);
    mutex_lock(&current.mutex);
    if (!current.loaded) {
        current.settings = *loaded;
        current.loaded = true;
    }
    tt::deleteObject(loaded);
    return current;
}

/** Queues saving the settings. Requires the lock. */
void queueSave(State& current) {
    if (current.saveQueued) {
        return;
    }
    if (file_ops_queue(saveSettings, nullptr, nullptr) == ERROR_NONE) {
        current.saveQueued = true;
    } else {
        LOG_E(TAG, "Failed to queue saving the settings");
    }
}

// endregion

Device* findStreamDevice() {
    Device* found = nullptr;
    device_for_each_of_type(&AUDIO_STREAM_TYPE, &found, [](Device* device, void* context) -> bool {
        if (device_is_ready(device)) {
            *static_cast<Device**>(context) = device;
            return false;
        }
        return true;
    });
    return found;
}

/** @return the directions that @a device supports, 0 when unknown */
int getCapabilities(Device* device) {
    AudioCodecDirection capabilities = AUDIO_CODEC_DIR_BOTH;
    if (audio_codec_get_capabilities(device, &capabilities) != ERROR_NONE) {
        return 0;
    }
    return capabilities;
}

} // namespace

extern "C" {

void audio_for_each_device(AudioCodecDirection direction, void* context, AudioDeviceCallback callback) {
    struct Search {
        AudioCodecDirection direction;
        void* context;
        AudioDeviceCallback callback;
    } search = { direction, context, callback };
    device_for_each_of_type(&AUDIO_CODEC_TYPE, &search, [](Device* device, void* searchContext) -> bool {
        auto* search = static_cast<Search*>(searchContext);
        if (!device_is_ready(device) || (getCapabilities(device) & search->direction) != search->direction) {
            return true;
        }
        return search->callback(device, search->context);
    });
}

error_t audio_get_default_device(AudioCodecDirection direction, char* out_name, size_t out_name_size) {
    auto& current = lockLoaded();
    const auto& name = isInput(direction) ? current.settings.defaultInput : current.settings.defaultOutput;
    error_t result = ERROR_NONE;
    if (name.size() >= out_name_size) {
        result = ERROR_BUFFER_OVERFLOW;
    } else {
        strcpy(out_name, name.c_str());
    }
    mutex_unlock(&current.mutex);
    return result;
}

error_t audio_set_default_device(AudioCodecDirection direction, const char* name) {
    const char* value = (name != nullptr) ? name : "";
    if (strlen(value) > AUDIO_DEVICE_NAME_MAX_LENGTH) {
        return ERROR_INVALID_ARGUMENT;
    }
    auto& current = lockLoaded();
    (isInput(direction) ? current.settings.defaultInput : current.settings.defaultOutput) = value;
    queueSave(current);
    mutex_unlock(&current.mutex);

    if (Device* stream = findStreamDevice()) {
        audio_stream_set_preferred_codec(stream, direction, value);
    }
    return ERROR_NONE;
}

bool audio_get_switch_to_new_devices() {
    auto& current = lockLoaded();
    const bool enabled = current.settings.switchToNewDevices;
    mutex_unlock(&current.mutex);
    return enabled;
}

void audio_set_switch_to_new_devices(bool enabled) {
    auto& current = lockLoaded();
    current.settings.switchToNewDevices = enabled;
    queueSave(current);
    mutex_unlock(&current.mutex);
}

Device* audio_get_active_device(AudioCodecDirection direction) {
    Device* stream = findStreamDevice();
    Device* codec = nullptr;
    if (stream == nullptr || audio_stream_get_codec(stream, direction, &codec) != ERROR_NONE) {
        return nullptr;
    }
    return codec;
}

void audio_get_device_settings(const char* name, AudioCodecDirection direction, AudioDeviceSettings* out_settings) {
    auto& current = lockLoaded();
    *out_settings = isInput(direction) ? DEFAULT_INPUT_SETTINGS : DEFAULT_OUTPUT_SETTINGS;
    for (const auto& entry : current.settings.devices) {
        if (entry.name == name) {
            *out_settings = isInput(direction) ? entry.input : entry.output;
            break;
        }
    }
    mutex_unlock(&current.mutex);
}

void audio_set_device_settings(const char* name, AudioCodecDirection direction, const AudioDeviceSettings* settings) {
    auto& current = lockLoaded();
    auto& entry = findOrAddDevice(current.settings, name, strlen(name));
    auto& target = isInput(direction) ? entry.input : entry.output;
    if (target.volume != settings->volume || target.muted != settings->muted) {
        target = *settings;
        queueSave(current);
    }
    mutex_unlock(&current.mutex);
}

bool audio_get_direction_enabled(AudioCodecDirection direction) {
    auto& current = lockLoaded();
    const bool enabled = isInput(direction) ? current.settings.inputEnabled : current.settings.outputEnabled;
    mutex_unlock(&current.mutex);
    return enabled;
}

void audio_set_direction_enabled(AudioCodecDirection direction, bool enabled) {
    auto& current = lockLoaded();
    bool& target = isInput(direction) ? current.settings.inputEnabled : current.settings.outputEnabled;
    if (target != enabled) {
        target = enabled;
        queueSave(current);
    }
    mutex_unlock(&current.mutex);
}

void audio_apply_settings() {
    Device* stream = findStreamDevice();
    if (stream == nullptr) {
        return;
    }
    for (const auto direction : { AUDIO_CODEC_DIR_INPUT, AUDIO_CODEC_DIR_OUTPUT }) {
        char name[AUDIO_DEVICE_NAME_MAX_LENGTH + 1];
        if (audio_get_default_device(direction, name, sizeof(name)) == ERROR_NONE) {
            audio_stream_set_preferred_codec(stream, direction, name);
        }
        // Fails for a direction without a device, which is fine
        audio_stream_set_enabled(stream, direction, audio_get_direction_enabled(direction));
        audio_apply_device_settings(direction);
    }
}

void audio_apply_device_settings(AudioCodecDirection direction) {
    Device* stream = findStreamDevice();
    Device* codec = nullptr;
    if (stream == nullptr || audio_stream_get_codec(stream, direction, &codec) != ERROR_NONE || codec == nullptr) {
        return;
    }
    AudioDeviceSettings settings;
    audio_get_device_settings(codec->name, direction, &settings);
    audio_stream_set_volume(stream, direction, settings.volume);
    audio_stream_set_mute(stream, direction, settings.muted);
}

/** A device that is connected becomes the default device of the directions that it supports */
void audio_on_device_event(Device* device, DeviceEvent event, void*) {
    if (event != DEVICE_EVENT_STARTED || device_get_type(device) != &AUDIO_CODEC_TYPE || !audio_get_switch_to_new_devices()) {
        return;
    }
    const int capabilities = getCapabilities(device);
    for (const auto direction : { AUDIO_CODEC_DIR_INPUT, AUDIO_CODEC_DIR_OUTPUT }) {
        if ((capabilities & direction) == direction) {
            LOG_I(TAG, "Switching %s to %s", isInput(direction) ? "input" : "output", device->name);
            audio_set_default_device(direction, device->name);
        }
    }
}

}
