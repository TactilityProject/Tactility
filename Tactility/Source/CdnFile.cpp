#include <Tactility/CdnFile.h>

#include <Tactility/BuildInfo.h>
#include <Tactility/file/File.h>

#include <generated_assets.h>

#include <http/download.h>
#include <tactility/filesystem/file.h>
#include <tactility/filesystem/path.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <cstdio>
#include <cstring>

namespace tt::cdn {

constexpr auto* TAG = "CdnFile";
constexpr auto* BASE_URL = "https://cdn.tactilityproject.org/";
constexpr auto* PARTIAL_SUFFIX = ".part";
/** How often the progress of a download is reported */
constexpr TickType_t PROGRESS_INTERVAL = pdMS_TO_TICKS(250);
/** How long a canceled download may take to stop writing its file */
constexpr TickType_t CANCEL_TIMEOUT = pdMS_TO_TICKS(5000);

error_t download(const ::std::string& cdnPath, const ::std::string& targetPath, TaskEventGroup* events, uint32_t stopBits, const ProgressFn& onProgress) {
    const ::std::string url = BASE_URL + cdnPath;
    HttpDownloadSubscription sub {};
    if (http_download_subscribe(&sub, events) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }
    // The trusted roots of the platform don't verify the CDN
    const auto* certificate = reinterpret_cast<const char*>(asset_certificates_GTS_Root_R4_pem);
    if (http_download_start(url.c_str(), certificate, targetPath.c_str(), &sub) != ERROR_NONE) {
        http_download_unsubscribe(&sub);
        return ERROR_RESOURCE;
    }
    while (true) {
        uint32_t flags = 0;
        task_event_group_wait(events, sub.bit | stopBits, false, &flags, onProgress ? PROGRESS_INTERVAL : portMAX_DELAY);
        if (flags == 0) {
            size_t received = 0;
            if (http_download_get_received(&sub, &received) == ERROR_NONE) {
                onProgress(received);
            }
            continue;
        }
        if (flags & stopBits) {
            http_download_cancel(&sub);
            // The download only stops writing its file when it ends, which a new download of the file must wait for
            if (!(flags & sub.bit) && task_event_group_wait(events, sub.bit, false, nullptr, CANCEL_TIMEOUT) != ERROR_NONE) {
                LOG_W(TAG, "The download of %s didn't stop in time", url.c_str());
            }
            http_download_unsubscribe(&sub);
            // The caller's own event loop handles them too
            task_event_group_signal(events, flags & stopBits);
            return ERROR_INVALID_STATE;
        }
        HttpDownloadEvent event {};
        if (http_download_poll(&sub, &event) == ERROR_NONE) {
            http_download_unsubscribe(&sub);
            if (event.type != HTTP_DOWNLOAD_EVENT_SUCCESS || event.status_code != 200) {
                LOG_E(TAG, "Download of %s failed (status %d)", url.c_str(), static_cast<int>(event.status_code));
                return ERROR_RESOURCE;
            }
            return ERROR_NONE;
        }
    }
}

/**
 * Moves the verified file onto the target. The target is moved aside first and restored when the move fails, as file systems
 * differ in whether a move replaces an existing file.
 */
static bool commitPartial(const ::std::string& partialPath, const ::std::string& targetPath) {
    if (!path_exists(targetPath.c_str())) {
        return file_move(partialPath.c_str(), targetPath.c_str(), false) == ERROR_NONE;
    }
    const auto backupPath = targetPath + ".old";
    if (path_exists(backupPath.c_str())) {
        file_remove(backupPath.c_str());
    }
    if (file_move(targetPath.c_str(), backupPath.c_str(), false) != ERROR_NONE) {
        return false;
    }
    if (file_move(partialPath.c_str(), targetPath.c_str(), false) != ERROR_NONE) {
        file_move(backupPath.c_str(), targetPath.c_str(), false);
        return false;
    }
    file_remove(backupPath.c_str());
    return true;
}

error_t downloadVerified(const ::std::string& cdnPath, const ::std::string& targetPath, size_t size, uint32_t crc32, TaskEventGroup* events, uint32_t stopBits, const ProgressFn& onProgress) {
    const auto partialPath = targetPath + PARTIAL_SUFFIX;
    if (!file::findOrCreateParentDirectory(targetPath, 0777)) {
        LOG_E(TAG, "Failed to create the folder of %s", targetPath.c_str());
        return ERROR_UNDEFINED;
    }
    const error_t error = download(cdnPath, partialPath, events, stopBits, onProgress);
    if (error != ERROR_NONE) {
        file_remove(partialPath.c_str());
        return error;
    }
    if (onProgress) {
        onProgress(size);
    }
    size_t downloadedSize = 0;
    uint32_t downloadedCrc = 0;
    if (!getFileSize(partialPath, downloadedSize) || downloadedSize != size || !getFileCrc32(partialPath, downloadedCrc) || downloadedCrc != crc32) {
        LOG_E(TAG, "%s is damaged", cdnPath.c_str());
        file_remove(partialPath.c_str());
        return ERROR_NOT_SUPPORTED;
    }
    if (!commitPartial(partialPath, targetPath)) {
        LOG_E(TAG, "Failed to move %s to %s", partialPath.c_str(), targetPath.c_str());
        file_remove(partialPath.c_str());
        return ERROR_UNDEFINED;
    }
    return ERROR_NONE;
}

error_t copyVerified(const ::std::string& sourcePath, const ::std::string& targetPath, size_t size, uint32_t crc32) {
    size_t sourceSize = 0;
    if (!getFileSize(sourcePath, sourceSize) || sourceSize != size) {
        return ERROR_NOT_SUPPORTED;
    }
    if (!file::findOrCreateParentDirectory(targetPath, 0777)) {
        return ERROR_UNDEFINED;
    }
    const auto partialPath = targetPath + PARTIAL_SUFFIX;
    FILE* source = fopen(sourcePath.c_str(), "rb");
    FILE* target = fopen(partialPath.c_str(), "wb");
    constexpr size_t CHUNK_SIZE = 4096;
    auto* buffer = static_cast<uint8_t*>(memory_alloc(CHUNK_SIZE));
    bool ok = source != nullptr && target != nullptr && buffer != nullptr;
    uint32_t crc = 0;
    size_t copied = 0;
    size_t read;
    while (ok && (read = fread(buffer, 1, CHUNK_SIZE, source)) > 0) {
        crc = updateCrc32(crc, buffer, read);
        ok = fwrite(buffer, 1, read, target) == read;
        copied += read;
    }
    ok = ok && ferror(source) == 0;
    if (buffer != nullptr) {
        memory_free(buffer);
    }
    if (source != nullptr) {
        fclose(source);
    }
    if (target != nullptr && fclose(target) != 0) {
        ok = false;
    }
    if (!ok) {
        LOG_E(TAG, "Failed to copy %s", sourcePath.c_str());
        file_remove(partialPath.c_str());
        return ERROR_UNDEFINED;
    }
    // The source can change after its size was checked
    if (copied != size || crc != crc32) {
        LOG_E(TAG, "%s is damaged", sourcePath.c_str());
        file_remove(partialPath.c_str());
        return ERROR_NOT_SUPPORTED;
    }
    if (!commitPartial(partialPath, targetPath)) {
        LOG_E(TAG, "Failed to move %s to %s", partialPath.c_str(), targetPath.c_str());
        file_remove(partialPath.c_str());
        return ERROR_UNDEFINED;
    }
    return ERROR_NONE;
}

::std::string getFirmwareDataPath() {
    ::std::string version = TT_VERSION;
    if (strcmp(tt_build_source, "local") == 0) {
        version = version.substr(0, version.find('-')) + "-dev";
    }
    return "firmware-data/" + version + "/";
}

::std::string getRemoteAssetPath(const RemoteAsset& asset) {
    const ::std::string path = asset.path;
    return getFirmwareDataPath() + path.substr(0, path.find_last_of('/') + 1) + asset.remote_name;
}

bool getFileSize(const ::std::string& path, size_t& size) {
    FILE* file = fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    const bool ok = fseek(file, 0, SEEK_END) == 0;
    const long position = ftell(file);
    fclose(file);
    if (!ok || position < 0) {
        return false;
    }
    size = static_cast<size_t>(position);
    return true;
}

bool getFileCrc32(const ::std::string& path, uint32_t& crc) {
    FILE* file = fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    constexpr size_t CHUNK_SIZE = 4096;
    auto* buffer = static_cast<uint8_t*>(memory_alloc(CHUNK_SIZE));
    if (buffer == nullptr) {
        fclose(file);
        return false;
    }
    crc = 0;
    size_t read;
    while ((read = fread(buffer, 1, CHUNK_SIZE, file)) > 0) {
        crc = updateCrc32(crc, buffer, read);
    }
    const bool ok = ferror(file) == 0;
    memory_free(buffer);
    fclose(file);
    return ok;
}

uint32_t updateCrc32(uint32_t crc, const uint8_t* data, size_t size) {
    crc = ~crc;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

}
