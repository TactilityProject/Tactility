// SPDX-License-Identifier: Apache-2.0
#include <sound/sound.h>
#include <tactility/audio_service.h>

#include <service/paths.h>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/recursive_mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/device_event.h>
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
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr auto* TAG = "sound";
constexpr auto* SERVICE_ID = "tactility.sound";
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

constexpr SoundDeviceSettings DEFAULT_INPUT_SETTINGS = { .volume = 90.0f, .muted = false };
constexpr SoundDeviceSettings DEFAULT_OUTPUT_SETTINGS = { .volume = 50.0f, .muted = false };

struct DeviceEntry {
    tt::std::string name;
    SoundDeviceSettings input = DEFAULT_INPUT_SETTINGS;
    SoundDeviceSettings output = DEFAULT_OUTPUT_SETTINGS;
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
    /** Orders binding a device with applying its settings, see sound_apply_device_settings(). Taken before mutex. */
    RecursiveMutex bindMutex {};
    bool loaded = false;
    bool saveQueued = false;
    Settings settings;
};

State& state() {
    static State* instance = [] {
        auto* result = tt::newObject<State>();
        check(result != nullptr);
        mutex_construct(&result->mutex);
        recursive_mutex_construct(&result->bindMutex);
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

struct LoadJob {
    Settings settings;
    /** False when the file couldn't be read, as opposed to a file that doesn't exist */
    bool loaded = false;
};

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
    auto* job = static_cast<LoadJob*>(context);
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (service_paths_get_user_data_path(SERVICE_ID, SETTINGS_FILE_NAME, path, sizeof(path)) != ERROR_NONE) {
        return;
    }
    PropertiesFile* file = properties_file_open(path);
    if (file == nullptr) {
        LOG_E(TAG, "Failed to read %s", path);
        return;
    }
    properties_file_for_each(file, readProperty, &job->settings);
    properties_file_discard(file);
    job->loaded = true;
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

/**
 * Runs @a work on the file operations task and waits for it
 * @return false when it couldn't be queued
 */
bool runFileOperation(file_ops_work_fn_t work, void* context) {
    if (file_ops_is_worker()) {
        work(context);
        return true;
    }
    TaskEventGroup group {};
    task_event_group_construct(&group);
    FileOpsSubscription subscription {};
    file_ops_tag(&subscription, "sound");
    bool completed = false;
    if (file_ops_subscribe(&subscription, &group) == ERROR_NONE) {
        if (file_ops_queue(work, context, &subscription) == ERROR_NONE) {
            completed = file_ops_await(&subscription, portMAX_DELAY) == ERROR_NONE;
        }
        file_ops_unsubscribe(&subscription);
    }
    task_event_group_destruct(&group);
    return completed;
}

/**
 * Locks the state, after the settings were loaded. When they couldn't be read, the state has the defaults
 * and isn't saved, so that the file keeps its settings. The next call tries to read them again.
 */
State& lockLoaded() {
    auto& current = state();
    mutex_lock(&current.mutex);
    if (current.loaded) {
        return current;
    }
    mutex_unlock(&current.mutex);
    // Loaded without the lock, as the file operations task can wait for it in saveSettings()
    auto* job = tt::newObject<LoadJob>();
    check(job != nullptr);
    const bool ran = runFileOperation(loadSettings, job);
    mutex_lock(&current.mutex);
    if (!current.loaded && ran && job->loaded) {
        current.settings = job->settings;
        current.loaded = true;
    }
    tt::deleteObject(job);
    return current;
}

/** Queues saving the settings. Requires the lock. */
void queueSave(State& current) {
    if (current.saveQueued) {
        return;
    }
    // Saving the defaults would replace the settings that couldn't be read
    if (!current.loaded) {
        LOG_W(TAG, "Not saving, as the settings couldn't be read");
        return;
    }
    if (file_ops_queue(saveSettings, nullptr, nullptr) == ERROR_NONE) {
        current.saveQueued = true;
    } else {
        LOG_E(TAG, "Failed to queue saving the settings");
    }
}

// endregion

std::atomic<bool> playPauseRequested(false);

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

void sound_for_each_device(AudioCodecDirection direction, void* context, SoundDeviceCallback callback) {
    struct Search {
        AudioCodecDirection direction;
        void* context;
        SoundDeviceCallback callback;
    } search = { direction, context, callback };
    device_for_each_of_type(&AUDIO_CODEC_TYPE, &search, [](Device* device, void* searchContext) -> bool {
        auto* search = static_cast<Search*>(searchContext);
        if (!device_is_ready(device) || (getCapabilities(device) & search->direction) != search->direction) {
            return true;
        }
        return search->callback(device, search->context);
    });
}

error_t sound_get_default_device(AudioCodecDirection direction, char* out_name, size_t out_name_size) {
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

error_t sound_set_default_device(AudioCodecDirection direction, const char* name) {
    const char* value = (name != nullptr) ? name : "";
    if (strlen(value) > SOUND_DEVICE_NAME_MAX_LENGTH) {
        return ERROR_INVALID_ARGUMENT;
    }
    // The binding and the settings that the change callback applies for it don't interleave with another one
    auto& bindState = state();
    recursive_mutex_lock(&bindState.bindMutex);
    auto& current = lockLoaded();
    (isInput(direction) ? current.settings.defaultInput : current.settings.defaultOutput) = value;
    queueSave(current);
    mutex_unlock(&current.mutex);

    if (Device* stream = findStreamDevice()) {
        audio_stream_set_preferred_codec(stream, direction, value);
    }
    recursive_mutex_unlock(&bindState.bindMutex);
    return ERROR_NONE;
}

bool sound_get_switch_to_new_devices() {
    auto& current = lockLoaded();
    const bool enabled = current.settings.switchToNewDevices;
    mutex_unlock(&current.mutex);
    return enabled;
}

void sound_set_switch_to_new_devices(bool enabled) {
    auto& current = lockLoaded();
    current.settings.switchToNewDevices = enabled;
    queueSave(current);
    mutex_unlock(&current.mutex);
}

Device* sound_get_active_device(AudioCodecDirection direction) {
    Device* stream = findStreamDevice();
    Device* codec = nullptr;
    if (stream == nullptr || audio_stream_get_codec(stream, direction, &codec) != ERROR_NONE) {
        return nullptr;
    }
    return codec;
}

void sound_get_device_settings(const char* name, AudioCodecDirection direction, SoundDeviceSettings* out_settings) {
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

void sound_set_device_settings(const char* name, AudioCodecDirection direction, const SoundDeviceSettings* settings) {
    auto& current = lockLoaded();
    auto& entry = findOrAddDevice(current.settings, name, strlen(name));
    auto& target = isInput(direction) ? entry.input : entry.output;
    if (target.volume != settings->volume || target.muted != settings->muted) {
        target = *settings;
        queueSave(current);
    }
    mutex_unlock(&current.mutex);
}

bool sound_get_direction_enabled(AudioCodecDirection direction) {
    auto& current = lockLoaded();
    const bool enabled = isInput(direction) ? current.settings.inputEnabled : current.settings.outputEnabled;
    mutex_unlock(&current.mutex);
    return enabled;
}

void sound_set_direction_enabled(AudioCodecDirection direction, bool enabled) {
    auto& current = lockLoaded();
    bool& target = isInput(direction) ? current.settings.inputEnabled : current.settings.outputEnabled;
    if (target != enabled) {
        target = enabled;
        queueSave(current);
    }
    mutex_unlock(&current.mutex);
}

float sound_get_output_volume() {
    float volume = 0.0f;
    if (Device* stream = findStreamDevice()) {
        audio_stream_get_volume(stream, AUDIO_CODEC_DIR_OUTPUT, &volume);
    }
    return volume;
}

void sound_set_output_volume(float percent) {
    if (Device* stream = findStreamDevice()) {
        audio_stream_set_volume(stream, AUDIO_CODEC_DIR_OUTPUT, percent);
    }
}

bool sound_is_output_muted() {
    bool muted = false;
    if (Device* stream = findStreamDevice()) {
        audio_stream_get_mute(stream, AUDIO_CODEC_DIR_OUTPUT, &muted);
    }
    return muted;
}

void sound_set_output_muted(bool muted) {
    if (Device* stream = findStreamDevice()) {
        audio_stream_set_mute(stream, AUDIO_CODEC_DIR_OUTPUT, muted);
    }
}

void sound_request_play_pause() {
    // Each call is one press, so two presses before the request is consumed cancel out
    bool expected = playPauseRequested.load();
    while (!playPauseRequested.compare_exchange_weak(expected, !expected)) {}
}

bool sound_consume_play_pause_request() {
    return playPauseRequested.exchange(false);
}

void sound_clear_play_pause_request() {
    playPauseRequested.store(false);
}

void sound_apply_settings() {
    Device* stream = findStreamDevice();
    if (stream == nullptr) {
        return;
    }
    auto& bindState = state();
    recursive_mutex_lock(&bindState.bindMutex);
    for (const auto direction : { AUDIO_CODEC_DIR_INPUT, AUDIO_CODEC_DIR_OUTPUT }) {
        char name[SOUND_DEVICE_NAME_MAX_LENGTH + 1];
        if (sound_get_default_device(direction, name, sizeof(name)) == ERROR_NONE) {
            audio_stream_set_preferred_codec(stream, direction, name);
        }
        // The stream keeps it for a direction without a device too
        audio_stream_set_enabled(stream, direction, sound_get_direction_enabled(direction));
        sound_apply_device_settings(direction);
    }
    recursive_mutex_unlock(&bindState.bindMutex);
}

void sound_apply_device_settings(AudioCodecDirection direction) {
    Device* stream = findStreamDevice();
    if (stream == nullptr) {
        return;
    }
    auto& bindState = state();
    recursive_mutex_lock(&bindState.bindMutex);
    // The stream sets the volume of the device that is bound when it's set. A device that is connected or
    // disconnected meanwhile binds another one, which then gets its own settings.
    Device* codec = nullptr;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (audio_stream_get_codec(stream, direction, &codec) != ERROR_NONE || codec == nullptr) {
            break;
        }
        SoundDeviceSettings settings;
        sound_get_device_settings(codec->name, direction, &settings);
        audio_stream_set_volume(stream, direction, settings.volume);
        audio_stream_set_mute(stream, direction, settings.muted);
        Device* bound = nullptr;
        audio_stream_get_codec(stream, direction, &bound);
        const bool changed = bound != nullptr && bound != codec;
        if (bound != nullptr) {
            device_put(bound);
        }
        device_put(codec);
        if (!changed) {
            break;
        }
    }
    recursive_mutex_unlock(&bindState.bindMutex);
}

/** A device that is connected becomes the default device of the directions that it supports */
void sound_on_device_event(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (event != DEVICE_EVENT_STARTED || device_get_type(device) != &AUDIO_CODEC_TYPE || !sound_get_switch_to_new_devices()) {
        return;
    }
    const int capabilities = getCapabilities(device);
    for (const auto direction : { AUDIO_CODEC_DIR_INPUT, AUDIO_CODEC_DIR_OUTPUT }) {
        if ((capabilities & direction) == direction) {
            LOG_I(TAG, "Switching %s to %s", isInput(direction) ? "input" : "output", device->name);
            sound_set_default_device(direction, device->name);
        }
    }
}

// Deprecated names, see <tactility/audio_service.h>

float tactility_audio_get_output_volume() {
    return sound_get_output_volume();
}

void tactility_audio_set_output_volume(float percent) {
    sound_set_output_volume(percent);
}

bool tactility_audio_is_output_muted() {
    return sound_is_output_muted();
}

void tactility_audio_set_output_muted(bool muted) {
    sound_set_output_muted(muted);
}

bool tactility_audio_consume_play_pause_request() {
    return sound_consume_play_pause_request();
}

void tactility_audio_clear_play_pause_request() {
    sound_clear_play_pause_request();
}

}
