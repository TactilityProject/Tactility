#include "SimulatorProfile.h"

#include "lv_conf.h"

#include <app/paths.h>
#include <tactility/log.h>

#include <cerrno>
#include <csignal>
#include <climits>
#include <iterator>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace simulator {

constexpr auto* TAG = "SimulatorProfile";
constexpr auto* PROFILE_DIRECTORY = "data/tactility";
constexpr auto* PROFILE_PATH = "data/tactility/simulator_profile.txt";
constexpr auto* DISPLAY_SETTINGS_DIRECTORY = "data/tactility/appdata/tactility.display";
constexpr auto* DISPLAY_SETTINGS_PATH = "data/tactility/appdata/tactility.display/display.properties";
constexpr auto* ORIENTATION_KEY = "orientation=";

static const Profile PROFILES[PROFILE_COUNT] = {
    { "Default", 640, 320, LV_DPI_DEF, false, 14, 100, 100, 1.0f, 1.0f, false, true, true },
    { "CL-32", 384, 168, 139, false, 14, 20, 0, 0.8f, 1.0f, true, true, false },
    { "LilyGO T-Deck", 320, 240, 143, false, 14, 40, 60, 1.0f, 1.0f, false, true, true },
    { "LilyGO T-Lora Pager", 480, 222, 227, false, 16, 40, 0, 1.0f, 0.0f, false, true, false },
    { "M5Stack Cardputer", 240, 135, 139, false, 14, 20, 0, 1.0f, 1.0f, false, true, false },
    { "M5Stack PaperS3", 540, 960, 235, true, 24, 100, 100, 1.0f, 1.0f, true, false, true },
    { "M5Stack Tab5",  1280, 720, 294, true, 29, 100, 100, 1.0f, 1.0f, false, true, true },
    { "Sixrig myPuter", 928, 272, 250, false, 24, 40, 60, 1.0f, 1.0f, false, true, true },
    { "Waveshare ESP32-S3-ePaper-3.97", 800, 480, 235, false, 24, 100, 100, 1.0f, 1.0f, true, false, false },
};

static size_t activeProfileIndex = 0;
static OrientationOverride activeOrientation = OrientationOverride::Default;
static char** processArguments = nullptr;
/** Absolute, because argv[0] can be a bare name that was found through PATH. Empty when it can't be resolved. */
static std::string executablePath;

const Profile& getProfile(size_t index) {
    return PROFILES[index < PROFILE_COUNT ? index : 0];
}

static const char* toString(OrientationOverride orientation) {
    switch (orientation) {
        case OrientationOverride::Landscape:
            return "landscape";
        case OrientationOverride::Portrait:
            return "portrait";
        default:
            return "default";
    }
}

/** The first line has the profile name, the optional second line the orientation */
static void loadSelection(size_t& profileIndex, OrientationOverride& orientation) {
    profileIndex = 0;
    orientation = OrientationOverride::Default;
    FILE* file = fopen(PROFILE_PATH, "r");
    if (file == nullptr) {
        return;
    }
    char name[64] = {};
    char orientationText[16] = {};
    const bool read = fgets(name, sizeof(name), file) != nullptr;
    if (read) {
        fgets(orientationText, sizeof(orientationText), file);
    }
    fclose(file);
    if (!read) {
        return;
    }
    name[strcspn(name, "\r\n")] = '\0';
    orientationText[strcspn(orientationText, "\r\n")] = '\0';
    for (size_t i = 0; i < PROFILE_COUNT; i++) {
        if (strcmp(PROFILES[i].name, name) == 0) {
            profileIndex = i;
        }
    }
    for (auto candidate : { OrientationOverride::Landscape, OrientationOverride::Portrait }) {
        if (strcmp(toString(candidate), orientationText) == 0) {
            orientation = candidate;
        }
    }
}

size_t loadSelectedProfileIndex() {
    size_t profileIndex;
    OrientationOverride orientation;
    loadSelection(profileIndex, orientation);
    return profileIndex;
}

OrientationOverride loadSelectedOrientation() {
    size_t profileIndex;
    OrientationOverride orientation;
    loadSelection(profileIndex, orientation);
    return orientation;
}

static const char* toDisplaySettingsValue(OrientationOverride orientation) {
    return orientation == OrientationOverride::Portrait ? "Portrait" : "Landscape";
}

/** Creates the folders of a path, like "mkdir -p" */
static void makeDirectories(const std::string& path) {
    for (size_t position = path.find('/'); position != std::string::npos; position = path.find('/', position + 1)) {
        mkdir(path.substr(0, position).c_str(), 0755);
    }
    mkdir(path.c_str(), 0755);
}

/**
 * The Display settings apply their saved orientation to the display. Writes the override there,
 * or removes the saved orientation so that the display's own orientation applies.
 */
static void applyOrientationToDisplaySettings(OrientationOverride orientation) {
    std::string kept;
    if (FILE* file = fopen(DISPLAY_SETTINGS_PATH, "r"); file != nullptr) {
        char line[256];
        while (fgets(line, sizeof(line), file) != nullptr) {
            if (strncmp(line, ORIENTATION_KEY, strlen(ORIENTATION_KEY)) != 0) {
                kept += line;
            }
        }
        fclose(file);
    }
    if (orientation != OrientationOverride::Default) {
        kept += std::string(ORIENTATION_KEY) + toDisplaySettingsValue(orientation) + "\n";
    } else if (kept.empty() && access(DISPLAY_SETTINGS_PATH, F_OK) != 0) {
        return;
    }

    makeDirectories(DISPLAY_SETTINGS_DIRECTORY);
    FILE* file = fopen(DISPLAY_SETTINGS_PATH, "w");
    if (file == nullptr) {
        LOG_E(TAG, "Failed to write %s", DISPLAY_SETTINGS_PATH);
        return;
    }
    fputs(kept.c_str(), file);
    fclose(file);
}

/**
 * The theming of the Appearance settings is tuned to the previous profile, so the new profile starts from its own defaults.
 * The settings are moved aside first, so they can be put back when the new profile isn't saved.
 */
struct AppearanceReset {
    std::string path;
    std::string backupPath;
    /** The settings were moved aside, and can be put back or removed for good */
    bool staged = false;

    /** @return false when the settings exist and couldn't be moved */
    bool stage() {
        char settingsPath[PATH_MAX];
        if (app_paths_get_user_data_path("tactility.appearance", "appearance.properties", settingsPath, sizeof(settingsPath)) != ERROR_NONE) {
            LOG_E(TAG, "Failed to find the Appearance settings");
            return false;
        }
        path = settingsPath;
        backupPath = path + ".reset";
        if (rename(path.c_str(), backupPath.c_str()) != 0) {
            if (errno == ENOENT) {
                return true;
            }
            LOG_E(TAG, "Failed to move %s", path.c_str());
            return false;
        }
        staged = true;
        return true;
    }

    void commit() {
        if (staged && remove(backupPath.c_str()) != 0) {
            LOG_W(TAG, "Failed to remove %s", backupPath.c_str());
        }
    }

    void rollback() {
        if (staged && rename(backupPath.c_str(), path.c_str()) != 0) {
            LOG_E(TAG, "Failed to restore %s", path.c_str());
        }
    }
};

bool saveSelection(size_t profileIndex, OrientationOverride orientation) {
    size_t savedProfileIndex;
    OrientationOverride savedOrientation;
    loadSelection(savedProfileIndex, savedOrientation);
    const bool changed = profileIndex != savedProfileIndex || orientation != savedOrientation;

    AppearanceReset appearanceReset;
    if (profileIndex != savedProfileIndex && !appearanceReset.stage()) {
        return false;
    }

    mkdir(PROFILE_DIRECTORY, 0755);
    FILE* file = fopen(PROFILE_PATH, "w");
    if (file == nullptr) {
        LOG_E(TAG, "Failed to write %s", PROFILE_PATH);
        appearanceReset.rollback();
        return false;
    }
    const bool written = fprintf(file, "%s\n%s\n", getProfile(profileIndex).name, toString(orientation)) > 0;
    if (fclose(file) != 0 || !written) {
        appearanceReset.rollback();
        return false;
    }
    appearanceReset.commit();
    if (changed) {
        applyOrientationToDisplaySettings(orientation);
    }
    return true;
}

void initActiveProfile() {
    loadSelection(activeProfileIndex, activeOrientation);
    LOG_I(TAG, "Profile: %s, orientation: %s", getProfile(activeProfileIndex).name, toString(activeOrientation));
}

size_t getActiveProfileIndex() {
    return activeProfileIndex;
}

OrientationOverride getActiveOrientation() {
    return activeOrientation;
}

static std::string resolveExecutablePath(const char* argv0) {
    char path[PATH_MAX];
#ifdef __APPLE__
    uint32_t size = sizeof(path);
    char resolved[PATH_MAX];
    if (_NSGetExecutablePath(path, &size) == 0 && realpath(path, resolved) != nullptr) {
        return resolved;
    }
#else
    const ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length > 0) {
        path[length] = '\0';
        return path;
    }
#endif
    // Only a path with a slash can be resolved without searching PATH
    if (strchr(argv0, '/') != nullptr && realpath(argv0, path) != nullptr) {
        return path;
    }
    return "";
}

void setProcessArguments(char** argv) {
    processArguments = argv;
    executablePath = resolveExecutablePath(argv[0]);
}

const std::string& getExecutablePath() {
    return executablePath;
}

void reboot() {
    if (processArguments == nullptr) {
        LOG_E(TAG, "Cannot reboot without process arguments");
        return;
    }
    // The FreeRTOS tick timer would outlive exec() and kill the new image with SIGALRM
    itimerval previousTimer = {};
    itimerval stopTimer = {};
    setitimer(ITIMER_REAL, &stopTimer, &previousTimer);

    // The FreeRTOS port signals threads for its ticks and its context switches. A signal that is pending or arrives while exec() replaces
    // the image would hit the new image before it installs its handlers, and its default action ends the process. Ignored signals are
    // dropped and stay ignored until the new image installs its own handlers. The blocked signals are inherited too, so none stay blocked.
    constexpr int SIGNALS[] = { SIGALRM, SIGUSR1, SIGUSR2 };
    struct sigaction previousActions[std::size(SIGNALS)] = {};
    struct sigaction ignore = {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    for (size_t i = 0; i < std::size(SIGNALS); i++) {
        sigaction(SIGNALS[i], &ignore, &previousActions[i]);
    }
    sigset_t noSignals;
    sigemptyset(&noSignals);
    sigset_t previousMask;
    pthread_sigmask(SIG_SETMASK, &noSignals, &previousMask);

    if (!executablePath.empty()) {
        execv(executablePath.c_str(), processArguments);
    } else {
        execvp(processArguments[0], processArguments);
    }
    LOG_E(TAG, "Failed to reboot: %s", strerror(errno));
    // This process keeps running, so it needs its signals and ticks again
    pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    for (size_t i = 0; i < std::size(SIGNALS); i++) {
        sigaction(SIGNALS[i], &previousActions[i], nullptr);
    }
    setitimer(ITIMER_REAL, &previousTimer, nullptr);
}

}
