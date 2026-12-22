// SPDX-License-Identifier: Apache-2.0
#include "LinuxSystemFirmware.h"
#include "LinuxDesktop.h"

#include <tactility/Memory.hpp>
#include <tactility/firmware/firmware.h>
#include <tactility/log.h>
#include <tactility/event.h>
#include <tactility/system_event.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <libgen.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

/** The download, which replaces the executable when it's activated */
struct FirmwareUpdateHandle {
    int fd;
    size_t written;
    size_t expected;
};

namespace linux_desktop {

namespace {

constexpr auto* TAG = "LinuxSystemFirmware";

struct State {
    char executable[PATH_MAX];
    /** The download, next to the executable, so it can replace it with a rename */
    char update[PATH_MAX];
    /** The executable before the last update, for a manual recovery */
    char previous[PATH_MAX];
    /** The file that activate() writes, with the inode of the activated executable */
    char marker[PATH_MAX];
    FirmwareUpdateHandle session;
    std::atomic<bool> sessionActive;
    bool finished;
    /** The result of the activated update, decided at startup. A success also needs the boot to complete. */
    FirmwareUpdateResult pendingResult;
    bool pendingResultKept;
};

State* state = nullptr;

bool makePath(char* path, const char* folder, const char* name) {
    return snprintf(path, PATH_MAX, "%s/%s", folder, name) < PATH_MAX;
}

bool writeAll(int fd, const void* data, size_t length) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (length > 0) {
        const ssize_t written = write(fd, bytes, length);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        bytes += written;
        length -= static_cast<size_t>(written);
    }
    return true;
}

bool isElfExecutable(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char magic[4] = {};
    const bool valid = read(fd, magic, sizeof(magic)) == sizeof(magic) && memcmp(magic, "\x7f" "ELF", sizeof(magic)) == 0;
    close(fd);
    return valid;
}

/** Compares the executable that an earlier activate() installed with the one that runs now */
void resolvePendingResult() {
    FILE* file = fopen(state->marker, "r");
    if (file == nullptr) {
        return;
    }
    unsigned long long device = 0;
    unsigned long long inode = 0;
    const bool parsed = fscanf(file, "%llu %llu", &device, &inode) == 2;
    fclose(file);
    struct stat running {};
    const bool succeeded = parsed && stat("/proc/self/exe", &running) == 0 && running.st_dev == device && running.st_ino == inode;
    state->pendingResult = succeeded ? FIRMWARE_UPDATE_RESULT_SUCCEEDED : FIRMWARE_UPDATE_RESULT_FAILED;
    LOG_I(TAG, "The update %s", succeeded ? "is running" : "doesn't run");
}

EventSubscription* bootCompletedSubscription = nullptr;

void onBootCompleted(const void*, const void*, size_t, void*) {
    state->pendingResultKept = true;
}

bool waitReady(void* /*ctx*/, uint32_t /*timeoutMs*/) {
    return true;
}

error_t getInfo(void* /*ctx*/, FirmwareInfo* info) {
    *info = {};
    utsname system {};
    if (uname(&system) == 0) {
        snprintf(info->name, sizeof(info->name), "linux-%s", system.machine);
    }
    unsigned major = 0, minor = 0, patch = 0;
    sscanf(TT_VERSION, "%u.%u.%u", &major, &minor, &patch);
    info->fw_major = major;
    info->fw_minor = minor;
    info->fw_patch = patch;
    return ERROR_NONE;
}

error_t getLayout(void* /*ctx*/, FirmwareLayout* layout) {
    *layout = {};
    return ERROR_NONE;
}

error_t beginUpdate(void* /*ctx*/, const FirmwareUpdateRequest* request, FirmwareUpdateHandle** handle) {
    bool expected = false;
    if (!state->sessionActive.compare_exchange_strong(expected, true)) {
        return ERROR_RESOURCE_BUSY;
    }
    const int fd = open(state->update, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    if (fd < 0) {
        LOG_E(TAG, "Failed to create %s: %s", state->update, strerror(errno));
        state->sessionActive = false;
        return ERROR_RESOURCE;
    }
    state->finished = false;
    state->session = { .fd = fd, .written = 0, .expected = request->image_size };
    *handle = &state->session;
    return ERROR_NONE;
}

error_t writeUpdate(FirmwareUpdateHandle* handle, const void* data, size_t length) {
    if (!writeAll(handle->fd, data, length)) {
        LOG_E(TAG, "Failed to write %s: %s", state->update, strerror(errno));
        return ERROR_RESOURCE;
    }
    handle->written += length;
    return ERROR_NONE;
}

error_t abortUpdate(FirmwareUpdateHandle* handle) {
    close(handle->fd);
    unlink(state->update);
    state->sessionActive = false;
    return ERROR_NONE;
}

error_t finishUpdate(FirmwareUpdateHandle* handle) {
    const bool synced = fsync(handle->fd) == 0;
    const bool closed = close(handle->fd) == 0;
    error_t error = ERROR_NONE;
    if (!synced || !closed) {
        LOG_E(TAG, "Failed to write %s: %s", state->update, strerror(errno));
        error = ERROR_RESOURCE;
    } else if (handle->expected > 0 && handle->written != handle->expected) {
        LOG_E(TAG, "The update has %zu bytes instead of %zu", handle->written, handle->expected);
        error = ERROR_INVALID_STATE;
    } else if (!isElfExecutable(state->update)) {
        LOG_E(TAG, "The update isn't an executable");
        error = ERROR_INVALID_STATE;
    }
    if (error == ERROR_NONE) {
        state->finished = true;
    } else {
        unlink(state->update);
    }
    state->sessionActive = false;
    return error;
}

/** Replaces the executable: the running process keeps the old one until it restarts */
error_t activate(void* /*ctx*/) {
    if (!state->finished) {
        return ERROR_INVALID_STATE;
    }
    unlink(state->previous);
    if (link(state->executable, state->previous) != 0) {
        LOG_W(TAG, "Failed to keep the previous executable as %s: %s", state->previous, strerror(errno));
    }
    if (rename(state->update, state->executable) != 0) {
        LOG_E(TAG, "Failed to replace %s: %s", state->executable, strerror(errno));
        return ERROR_RESOURCE;
    }
    state->finished = false;
    struct stat installed {};
    FILE* marker = stat(state->executable, &installed) == 0 ? fopen(state->marker, "w") : nullptr;
    if (marker == nullptr) {
        LOG_W(TAG, "Failed to store the update, so its result isn't reported");
        return ERROR_NONE;
    }
    const bool written = fprintf(marker, "%llu %llu\n", static_cast<unsigned long long>(installed.st_dev), static_cast<unsigned long long>(installed.st_ino)) > 0;
    if (fclose(marker) != 0 || !written) {
        // A partial marker would report the update as failed
        unlink(state->marker);
        LOG_W(TAG, "Failed to store the update, so its result isn't reported");
    }
    return ERROR_NONE;
}

error_t takeUpdateResult(void* /*ctx*/, FirmwareUpdateResult* result) {
    *result = FIRMWARE_UPDATE_RESULT_NONE;
    if (state->pendingResult == FIRMWARE_UPDATE_RESULT_NONE ||
        (state->pendingResult == FIRMWARE_UPDATE_RESULT_SUCCEEDED && !state->pendingResultKept)) {
        return ERROR_NONE;
    }
    if (unlink(state->marker) != 0 && errno != ENOENT) {
        LOG_E(TAG, "Failed to clear the update result: %s", strerror(errno));
        return ERROR_RESOURCE;
    }
    *result = state->pendingResult;
    state->pendingResult = FIRMWARE_UPDATE_RESULT_NONE;
    return ERROR_NONE;
}

const FirmwareOps systemFirmwareOps = {
    .wait_ready = waitReady,
    .get_info = getInfo,
    .begin = beginUpdate,
    .write = writeUpdate,
    .finish = finishUpdate,
    .abort = abortUpdate,
    .activate = activate,
    .get_layout = getLayout,
    .take_update_result = takeUpdateResult,
};

} // namespace

error_t systemFirmwareRegister() {
    const char* executable = getExecutablePath();
    if (executable[0] == '\0') {
        return ERROR_NOT_SUPPORTED;
    }
    char folder[PATH_MAX];
    strcpy(folder, executable);
    dirname(folder);
    // An installation that the user can't write, e.g. one of root in /opt, is updated by hand
    if (access(folder, W_OK) != 0) {
        LOG_I(TAG, "%s isn't writable, so updates are installed by hand", folder);
        return ERROR_NOT_SUPPORTED;
    }
    if (state == nullptr) {
        state = tt::newObject<State>();
        if (state == nullptr) {
            return ERROR_OUT_OF_MEMORY;
        }
    }
    strcpy(state->executable, executable);
    const char* name = basename(state->executable);
    char update[NAME_MAX + 1];
    char previous[NAME_MAX + 1];
    char marker[NAME_MAX + 1];
    if (snprintf(update, sizeof(update), "%s.update", name) >= static_cast<int>(sizeof(update)) ||
        snprintf(previous, sizeof(previous), "%s.old", name) >= static_cast<int>(sizeof(previous)) ||
        snprintf(marker, sizeof(marker), "%s.update-result", name) >= static_cast<int>(sizeof(marker)) ||
        !makePath(state->update, folder, update) || !makePath(state->previous, folder, previous) ||
        !makePath(state->marker, folder, marker)) {
        return ERROR_NOT_SUPPORTED;
    }
    // A download that was interrupted by an exit
    unlink(state->update);
    resolvePendingResult();
    const error_t error = event_subscribe_callback(system_event_channel(KERNEL_EVENT_BOOT_COMPLETED), nullptr, onBootCompleted, nullptr, &bootCompletedSubscription);
    if (error != ERROR_NONE) {
        return error;
    }
    return firmware_register(FIRMWARE_ID_SYSTEM, &systemFirmwareOps, nullptr);
}

void systemFirmwareUnregister() {
    if (state == nullptr) {
        return;
    }
    firmware_unregister(FIRMWARE_ID_SYSTEM);
    if (bootCompletedSubscription != nullptr) {
        event_unsubscribe(bootCompletedSubscription);
        bootCompletedSubscription = nullptr;
    }
}

} // namespace linux_desktop
