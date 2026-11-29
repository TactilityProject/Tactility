#include <Tactility/lvgl/FontFiles.h>

#include <Tactility/CdnFile.h>
#include <Tactility/file/File.h>

#include <tactility/log.h>
#include <tactility/paths.h>

#include <cstring>
#include <dirent.h>
#include <vector>

namespace tt::lvgl {

constexpr auto* TAG = "FontFiles";
constexpr auto* FONTS_ASSET_FOLDER = "fonts/";

namespace {

bool isFont(const RemoteAsset& asset) {
    return strncmp(asset.path, FONTS_ASSET_FOLDER, strlen(FONTS_ASSET_FOLDER)) == 0;
}

::std::string getDirectory() {
    char dataPath[128];
    if (paths_get_data_path(dataPath, sizeof(dataPath)) != ERROR_NONE) {
        return "";
    }
    return ::std::string(dataPath) + "/system/fonts";
}

}

const RemoteAsset* findSystemFontFile(const char* assetPath) {
    for (size_t i = 0; i < generated_remote_assets_count; i++) {
        if (strcmp(generated_remote_assets[i].path, assetPath) == 0) {
            return &generated_remote_assets[i];
        }
    }
    return nullptr;
}

size_t getSystemFontFileCount() {
    size_t count = 0;
    for (size_t i = 0; i < generated_remote_assets_count; i++) {
        count += isFont(generated_remote_assets[i]) ? 1 : 0;
    }
    return count;
}

const RemoteAsset& getSystemFontFile(size_t index) {
    for (size_t i = 0; i < generated_remote_assets_count; i++) {
        if (isFont(generated_remote_assets[i])) {
            if (index == 0) {
                return generated_remote_assets[i];
            }
            index--;
        }
    }
    return generated_remote_assets[0];
}

::std::string getSystemFontFilePath(const RemoteAsset& asset) {
    const auto directory = getDirectory();
    return directory.empty() ? directory : file::getChildPath(directory, asset.remote_name);
}

bool isSystemFontFileDownloaded(const RemoteAsset& asset) {
    const auto path = getSystemFontFilePath(asset);
    size_t size = 0;
    return !path.empty() && cdn::getFileSize(path, size) && size == asset.size;
}

bool isSystemFontFileAvailable(const RemoteAsset& asset) {
    return asset.data != nullptr || isSystemFontFileDownloaded(asset);
}

bool areSystemFontFilesAvailable() {
    for (const char* assetPath : { SYSTEM_FONT_TEXT, SYSTEM_FONT_MONO, SYSTEM_FONT_EMOJI, SYSTEM_FONT_ICONS }) {
        const RemoteAsset* asset = findSystemFontFile(assetPath);
        if (asset != nullptr && !isSystemFontFileAvailable(*asset)) {
            return false;
        }
    }
    return true;
}

error_t downloadSystemFontFile(const RemoteAsset& asset, TaskEventGroup* events, uint32_t stopBits) {
    const auto path = getSystemFontFilePath(asset);
    if (path.empty()) {
        return ERROR_UNDEFINED;
    }
    const auto cdnPath = cdn::getRemoteAssetPath(asset);
    LOG_I(TAG, "Downloading %s", cdnPath.c_str());
    return cdn::downloadVerified(cdnPath, path, asset.size, asset.crc32, events, stopBits);
}

bool deleteSystemFontFile(const RemoteAsset& asset) {
    const auto path = getSystemFontFilePath(asset);
    return !path.empty() && file::deleteFile(path);
}

void deleteStaleSystemFontFiles() {
    const auto directory = getDirectory();
    if (directory.empty()) {
        return;
    }
    DIR* dir = opendir(directory.c_str());
    if (dir == nullptr) {
        return;
    }
    ::std::vector<::std::string> stale;
    while (const dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        bool used = false;
        for (size_t i = 0; i < generated_remote_assets_count && !used; i++) {
            used = isFont(generated_remote_assets[i]) && strcmp(generated_remote_assets[i].remote_name, entry->d_name) == 0;
        }
        if (!used) {
            stale.push_back(file::getChildPath(directory, entry->d_name));
        }
    }
    closedir(dir);
    for (const auto& path : stale) {
        LOG_I(TAG, "Deleting stale %s", path.c_str());
        file::deleteFile(path);
    }
}

}
