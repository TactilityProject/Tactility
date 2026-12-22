#pragma once

#include <generated_assets.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/error.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

/** Files that the firmware downloads from the Tactility CDN */
namespace tt::cdn {

/** Called while a file downloads, with the number of bytes that are written so far */
using ProgressFn = ::std::function<void(size_t bytes)>;

/**
 * Downloads a file of the CDN. Blocks.
 * @param[in] cdnPath the path on the CDN, e.g. "firmware-data/0.8.0/fonts/AdwaitaSans-53b8b701.ttf"
 * @param[in] events the event group to wait on
 * @param[in] stopBits bits of @a events that cancel the download. They stay signalled.
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_STATE canceled
 * @retval ERROR_RESOURCE the download failed
 */
error_t download(const ::std::string& cdnPath, const ::std::string& targetPath, TaskEventGroup* events, uint32_t stopBits, const ProgressFn& onProgress = nullptr);

/**
 * Downloads a file of the CDN next to @a targetPath, checks its size and CRC32 and moves it to @a targetPath. Blocks.
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_STATE canceled
 * @retval ERROR_RESOURCE the download failed
 * @retval ERROR_NOT_SUPPORTED the downloaded file is damaged
 * @retval ERROR_UNDEFINED the file couldn't be moved
 */
error_t downloadVerified(const ::std::string& cdnPath, const ::std::string& targetPath, size_t size, uint32_t crc32, TaskEventGroup* events, uint32_t stopBits, const ProgressFn& onProgress = nullptr);

/**
 * Copies a file that was obtained another way, e.g. from an SD card, checks its size and CRC32 and moves it to @a targetPath.
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_SUPPORTED the file isn't the expected one
 * @retval ERROR_UNDEFINED the file couldn't be read, written or moved
 */
error_t copyVerified(const ::std::string& sourcePath, const ::std::string& targetPath, size_t size, uint32_t crc32);

/**
 * @return the folder on the CDN with the files that this firmware downloads: "firmware-data/<TT_VERSION>/".
 * Nothing is uploaded for local builds. They use the files of the develop channel: "firmware-data/<version>-dev/".
 */
::std::string getFirmwareDataPath();

/**
 * @return the path of a remote asset on the CDN: "<folder>/<stem><extension>" of Data/system_resources
 * is at "<folder>/<stem>-<crc32><extension>" in getFirmwareDataPath()
 */
::std::string getRemoteAssetPath(const RemoteAsset& asset);

/** @return false when the file doesn't exist */
bool getFileSize(const ::std::string& path, size_t& size);

bool getFileCrc32(const ::std::string& path, uint32_t& crc);

/** The CRC-32 (IEEE 802.3) of data, continuing from @a crc, which starts at 0 */
uint32_t updateCrc32(uint32_t crc, const uint8_t* data, size_t size);

}
