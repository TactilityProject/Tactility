#include <tactility/filesystem/fs.h>
#include <Tactility/app/setup/Setup.h>

#include <Tactility/file/File.h>

#include <tactility/log.h>
#include <tactility/paths.h>

#include <cstdlib>
#include <cstring>
#include <iterator>

// Included last, as it makes std:: resolve to tt::std
#include <Tactility/app/setup/SetupPrivate.h>

namespace tt::app::setup {

constexpr auto* TAG = "setup";

struct StepVersion {
    const char* id;
    int version;
};

/** Increase the version of a step when it changes, so users see that step again */
constexpr StepVersion STEP_VERSIONS[] = {
    { "language", 5 },
    { "wifi", 5 },
    { "location", 5 },
    { "timezone", 5 },
    { "satellitetime", 5 },
    { "mesh", 5 },
};

static bool getCompletedMarkerPath(::std::string& outPath) {
    char path[128];
    if (paths_get_data_path(path, sizeof(path)) != ERROR_NONE) {
        return false;
    }
    outPath = ::std::string(path) + "/.setup_complete";
    return true;
}

/**
 * Reads the marker, which has an "id=version" line for each completed step.
 * @param[out] completed the completed version of each step of STEP_VERSIONS, 0 when it wasn't completed
 * @param[out] isLegacy true when the marker has the legacy format
 * @return false when the setup never completed
 */
static bool loadCompletedVersions(int (&completed)[::std::size(STEP_VERSIONS)], bool& isLegacy) {
    for (auto& version : completed) {
        version = 0;
    }
    isLegacy = false;
    ::std::string path;
    if (!getCompletedMarkerPath(path)) {
        LOG_E(TAG, "Setup path not found");
        return false;
    }
    if (file_replace_recover(path.c_str()) != ERROR_NONE) {
        return false;
    }
    const auto content = file::readString(path);
    if (content == nullptr) {
        return true;
    }
    auto* text = reinterpret_cast<char*>(content.get());
    if (strchr(text, '=') == nullptr) {
        // A legacy marker, from before the steps had versions, holds one version for every step. Empty means version 1.
        isLegacy = true;
        const int legacyVersion = text[0] == '\0' ? 1 : atoi(text);
        for (auto& version : completed) {
            version = legacyVersion;
        }
        return true;
    }
    char* save = nullptr;
    for (char* line = strtok_r(text, "\r\n", &save); line != nullptr; line = strtok_r(nullptr, "\r\n", &save)) {
        char* separator = strchr(line, '=');
        if (separator == nullptr) {
            continue;
        }
        *separator = '\0';
        for (size_t i = 0; i < ::std::size(STEP_VERSIONS); i++) {
            if (strcmp(STEP_VERSIONS[i].id, line) == 0) {
                completed[i] = atoi(separator + 1);
            }
        }
    }
    return true;
}

bool loadPendingSteps(tt::std::vector<const char*>& pending) {
    pending.clear();
    int completed[::std::size(STEP_VERSIONS)];
    bool isLegacy;
    const bool wasCompleted = loadCompletedVersions(completed, isLegacy);
    for (size_t i = 0; i < ::std::size(STEP_VERSIONS); i++) {
        if (completed[i] < STEP_VERSIONS[i].version && isStepAvailable(STEP_VERSIONS[i].id)) {
            pending.push_back(STEP_VERSIONS[i].id);
        }
    }
    // A legacy marker of a setup that needs nothing more is saved in the current format
    if (isLegacy && wasCompleted && pending.empty()) {
        markCompleted();
    }
    return wasCompleted;
}

bool isCompleted() {
    tt::std::vector<const char*> pending;
    return loadPendingSteps(pending) && pending.empty();
}

void markCompleted() {
    ::std::string path;
    if (!getCompletedMarkerPath(path)) {
        return;
    }
    int completed[::std::size(STEP_VERSIONS)];
    bool isLegacy;
    loadCompletedVersions(completed, isLegacy);
    // Steps that this device doesn't have keep the version they were completed in
    ::std::string content;
    for (size_t i = 0; i < ::std::size(STEP_VERSIONS); i++) {
        const int version = isStepAvailable(STEP_VERSIONS[i].id) ? STEP_VERSIONS[i].version : completed[i];
        if (version > 0) {
            content += ::std::string(STEP_VERSIONS[i].id) + "=" + ::std::to_string(version) + "\n";
        }
    }
    if (!file::writeString(path, content)) {
        LOG_E(TAG, "Failed to save setup completion marker");
    }
}

}
