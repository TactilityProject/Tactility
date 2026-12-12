#include "LinuxDesktop.h"
#include "drivers/DrmDisplay.h"

#include <tactility/log.h>
#include <tactility/paths.h>
#include <tactility/posix_host.h>

#include <SDL2/SDL.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <libgen.h>
#include <linux/kd.h>
#include <dirent.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace linux_desktop {

constexpr auto* TAG = "LinuxDesktop";
constexpr uint16_t WINDOWED_WIDTH = 1280;
constexpr uint16_t WINDOWED_HEIGHT = 720;

static Mode mode = Mode::Desktop;
static uint16_t width = WINDOWED_WIDTH;
static uint16_t height = WINDOWED_HEIGHT;
static bool fullscreen = true;
static DrmDisplay* drm_display = nullptr;
/** From --dpi, 0 when not set */
static uint16_t requested_dpi = 0;
static uint16_t dpi = 0;
static uint16_t font_size = 0;

// The font size for a DPI, as on the devices (see device.py)
constexpr int REFERENCE_DPI = 143;
constexpr int REFERENCE_FONT_SIZE = 14;

/** Written to end Tactility in kiosk mode, read by the main thread */
static int exit_event_fd = -1;

/** The path of the executable, empty when unknown */
static char executable_path[PATH_MAX] = "";
/** The arguments that Tactility was started with, for a restart */
static char** start_arguments = nullptr;
static std::atomic<bool> restart_requested { false };

/** The console state that kiosk mode changes, restored on exit */
static int saved_keyboard_mode = -1;
static bool console_in_graphics_mode = false;

/** The data folder is next to the executable, so the app works from any working directory */
static void prepareDataFolder() {
    const ssize_t length = readlink("/proc/self/exe", executable_path, sizeof(executable_path) - 1);
    if (length <= 0) {
        executable_path[0] = '\0';
        LOG_E(TAG, "Failed to resolve the executable path, using the working directory");
    } else {
        executable_path[length] = '\0';
        char folder[PATH_MAX];
        strcpy(folder, executable_path);
        if (chdir(dirname(folder)) != 0) {
            LOG_E(TAG, "Failed to change the working directory to %s", folder);
        }
    }

    // The platform registers "data" relative to the working directory
    mkdir("data", 0755);
    // Must stay valid while the process runs
    char* data_path = realpath("data", nullptr);
    if (data_path != nullptr) {
        paths_set_root_path_override(data_path);
    } else {
        LOG_E(TAG, "Failed to resolve the data folder");
    }
}

static void detectDesktopResolution() {
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        LOG_E(TAG, "SDL_InitSubSystem failed: %s", SDL_GetError());
        return;
    }

    SDL_DisplayMode display_mode;
    if (SDL_GetDesktopDisplayMode(0, &display_mode) != 0) {
        LOG_E(TAG, "Failed to get the desktop resolution: %s", SDL_GetError());
        return;
    }

    if (fullscreen) {
        width = static_cast<uint16_t>(display_mode.w);
        height = static_cast<uint16_t>(display_mode.h);
    } else if (display_mode.w < WINDOWED_WIDTH || display_mode.h < WINDOWED_HEIGHT) {
        width = static_cast<uint16_t>(display_mode.w / 2);
        height = static_cast<uint16_t>(display_mode.h / 2);
    }
    LOG_I(TAG, "Desktop %dx%d, display %ux%u%s", display_mode.w, display_mode.h, width, height, fullscreen ? " fullscreen" : "");
}

static void restoreConsole() {
    if (saved_keyboard_mode >= 0) {
        ioctl(STDIN_FILENO, KDSKBMODE, saved_keyboard_mode);
        saved_keyboard_mode = -1;
    }
    if (console_in_graphics_mode) {
        ioctl(STDIN_FILENO, KDSETMODE, KD_TEXT);
        console_in_graphics_mode = false;
    }
    if (drm_display != nullptr) {
        drm_display_restore_console(drm_display);
    }
}

/** The console stops drawing text and stops taking keys, as the keys are read from the input devices directly */
static void takeOverConsole() {
    if (!isatty(STDIN_FILENO)) {
        return;
    }
    if (ioctl(STDIN_FILENO, KDSETMODE, KD_GRAPHICS) == 0) {
        console_in_graphics_mode = true;
    }
    int keyboard_mode;
    if (ioctl(STDIN_FILENO, KDGKBMODE, &keyboard_mode) == 0 && ioctl(STDIN_FILENO, KDSKBMODE, K_OFF) == 0) {
        saved_keyboard_mode = keyboard_mode;
    }
}

static bool prepareKiosk() {
    static DrmDisplay display;
    if (!drm_display_open(&display)) {
        return false;
    }
    drm_display = &display;
    width = display.width;
    height = display.height;
    takeOverConsole();
    atexit(restoreConsole);
    return true;
}

static void chooseScale() {
    if (requested_dpi != 0) {
        dpi = requested_dpi;
        font_size = static_cast<uint16_t>(std::clamp((REFERENCE_FONT_SIZE * dpi + REFERENCE_DPI / 2) / REFERENCE_DPI, 10, 64));
    } else {
        // Monitors are viewed from further away than handheld displays, so the UI scales with the resolution
        const int short_side = std::min(width, height);
        int size = std::clamp(short_side / 60, 14, 32);
        // A small screen of which the size is known gets the size of the devices, when that's larger
        if (drm_display != nullptr && drm_display->width_mm > 0) {
            const int physical_dpi = static_cast<int>(width * 254 / (drm_display->width_mm * 10));
            size = std::max(size, (REFERENCE_FONT_SIZE * physical_dpi + REFERENCE_DPI / 2) / REFERENCE_DPI);
        }
        font_size = static_cast<uint16_t>(size);
        dpi = static_cast<uint16_t>((font_size * REFERENCE_DPI + REFERENCE_FONT_SIZE / 2) / REFERENCE_FONT_SIZE);
    }
    LOG_I(TAG, "UI at %u DPI with font size %u", dpi, font_size);
}

/** An unknown option must not start another mode than the user meant */
[[noreturn]] static void exitWithUsage(const char* option) {
    if (strcmp(option, "--wm") == 0) {
        LOG_E(TAG, "The option --wm was renamed to --kiosk. Run install.sh --kiosk to update the start at login.");
    } else {
        LOG_E(TAG, "Unknown option: %s", option);
    }
    LOG_E(TAG, "Usage: Tactility [--windowed] [--kiosk] [--dpi <number>]");
    exit(2);
}

/** SDL falls back to drawing on the console itself without a desktop, which has no usable input */
static void requireDesktop() {
    if (getenv("DISPLAY") == nullptr && getenv("WAYLAND_DISPLAY") == nullptr && getenv("SDL_VIDEODRIVER") == nullptr) {
        LOG_E(TAG, "No desktop found: DISPLAY and WAYLAND_DISPLAY are not set. Use --kiosk to run without a desktop.");
        exit(1);
    }
}

/**
 * Runs as the last exit handler, after the console was restored. The path is executed again rather than /proc/self/exe,
 * which still refers to the old executable after an update replaced it.
 */
static void restartIfRequested() {
    if (!restart_requested || executable_path[0] == '\0') {
        return;
    }
    // The log of the kernel may be gone during exit
    fprintf(stderr, "Restarting\n");
    // The new process must not inherit e.g. the screen of kiosk mode, which only one process can drive
    closefrom(STDERR_FILENO + 1);
    execv(executable_path, start_arguments);
    fprintf(stderr, "Failed to restart %s: %s\n", executable_path, strerror(errno));
}

void prepare(int argc, char** argv) {
    start_arguments = argv;
    // Registered first, so it runs after the other exit handlers
    atexit(restartIfRequested);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--windowed") == 0) {
            fullscreen = false;
        } else if (strcmp(argv[i], "--kiosk") == 0) {
            mode = Mode::Kiosk;
        } else if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) {
            requested_dpi = static_cast<uint16_t>(std::clamp(atoi(argv[++i]), 0, 1000));
        } else {
            exitWithUsage(argv[i]);
        }
    }
    if (mode == Mode::Desktop) {
        requireDesktop();
    }
    prepareDataFolder();
    if (mode == Mode::Kiosk) {
        if (!prepareKiosk()) {
            LOG_E(TAG, "Can't drive the screen. A desktop or another program might be using it.");
            exit(1);
        }
    } else {
        detectDesktopResolution();
    }
    chooseScale();
}

Mode getMode() { return mode; }
uint16_t getWidth() { return width; }
uint16_t getHeight() { return height; }
bool isFullscreen() { return fullscreen; }
uint16_t getDpi() { return dpi; }
uint16_t getFontSize() { return font_size; }
DrmDisplay* getDrmDisplay() { return drm_display; }
const char* getExecutablePath() { return executable_path; }

static void signalExit() {
    const uint64_t value = 1;
    // Async signal safe
    (void)!write(exit_event_fd, &value, sizeof(value));
}

static void onExitSignal(int) {
    signalExit();
}

void runKiosk(void (*main_function)()) {
    exit_event_fd = eventfd(0, EFD_CLOEXEC);
    if (exit_event_fd < 0) {
        LOG_E(TAG, "Failed to create the exit event: %s", strerror(errno));
        exit(1);
    }
    // FreeRTOS tasks unblock all signals while they run, so a signal can arrive on any thread: a handler takes it there
    struct sigaction action = {};
    action.sa_handler = onExitSignal;
    action.sa_flags = SA_RESTART;
    sigfillset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGHUP, &action, nullptr);

    posix_host_start(main_function);

    uint64_t value = 0;
    while (read(exit_event_fd, &value, sizeof(value)) != sizeof(value)) {
        if (errno != EINTR && errno != EAGAIN) {
            LOG_E(TAG, "Failed to wait for the exit event: %s", strerror(errno));
            break;
        }
    }
    LOG_I(TAG, "Exiting");
    // exit() runs restoreConsole()
    exit(0);
}

void requestExit() {
    if (mode == Mode::Kiosk) {
        signalExit();
    } else {
        SDL_Event event = {};
        event.type = SDL_QUIT;
        SDL_PushEvent(&event);
    }
}

void requestRestart() {
    restart_requested = true;
    requestExit();
}

/** The screen stays lit with the last frame after Linux halts, unless the backlight is off */
static void turnOffScreen() {
    if (drm_display != nullptr && drm_display->pixels != nullptr) {
        memset(drm_display->pixels, 0, drm_display->size);
    }
    DIR* directory = opendir("/sys/class/backlight");
    if (directory == nullptr) {
        return;
    }
    while (const dirent* entry = readdir(directory)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), "/sys/class/backlight/%s/brightness", entry->d_name);
        FILE* file = fopen(path, "w");
        if (file != nullptr) {
            fputs("0", file);
            fclose(file);
        }
    }
    closedir(directory);
}

/** @param[in] action e.g. "poweroff" or "reboot". logind allows it to the user of the active console session. */
static bool runSystemctl(const char* action) {
    char systemctl[] = "systemctl";
    char* arguments[] = { systemctl, const_cast<char*>(action), nullptr };
    pid_t pid;
    int status = 0;
    if (posix_spawnp(&pid, "systemctl", nullptr, nullptr, arguments, environ) == 0 &&
        waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return true;
    }
    LOG_E(TAG, "systemctl %s failed (only the user of the active console session may)", action);
    return false;
}

bool requestPowerOff() {
    if (mode == Mode::Kiosk && runSystemctl("poweroff")) {
        turnOffScreen();
        return true;
    }
    requestExit();
    return true;
}

/** The time that the system spent suspended since it booted */
static int64_t getSuspendedNanos() {
    timespec boot {};
    timespec monotonic {};
    clock_gettime(CLOCK_BOOTTIME, &boot);
    clock_gettime(CLOCK_MONOTONIC, &monotonic);
    return (boot.tv_sec - monotonic.tv_sec) * 1000000000LL + (boot.tv_nsec - monotonic.tv_nsec);
}

bool canSuspend() {
    FILE* file = fopen("/sys/power/state", "r");
    if (file == nullptr) {
        return false;
    }
    char states[64] = "";
    const bool read = fgets(states, sizeof(states), file) != nullptr;
    fclose(file);
    return read && strstr(states, "mem") != nullptr;
}

bool requestSuspend() {
    if (mode != Mode::Kiosk) {
        return false;
    }
    const int64_t suspended_before = getSuspendedNanos();
    // systemctl returns when the suspend is queued, so this waits until the clock that runs during the suspend moved ahead
    if (!runSystemctl("suspend")) {
        return false;
    }
    // The clocks only drift apart while the system is suspended, so a small threshold doesn't give false positives
    constexpr int64_t MIN_SUSPENDED_NANOS = 10000000LL;
    constexpr useconds_t POLL_INTERVAL_US = 100000;
    constexpr int MAX_POLLS = 100;
    for (int i = 0; i < MAX_POLLS; i++) {
        if (getSuspendedNanos() - suspended_before >= MIN_SUSPENDED_NANOS) {
            return true;
        }
        usleep(POLL_INTERVAL_US);
    }
    LOG_E(TAG, "The system didn't suspend");
    return false;
}

void requestReboot() {
    if (mode == Mode::Kiosk && runSystemctl("reboot")) {
        turnOffScreen();
        return;
    }
    requestRestart();
}

} // namespace linux_desktop
