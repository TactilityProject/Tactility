#pragma once

#include <generated_assets.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/error.h>

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * The TTFs of the system fonts aren't part of the firmware: the fonts of the default font size are.
 * The TTFs are downloaded from the CDN when the fonts are needed at another size.
 */
namespace tt::lvgl {

constexpr auto* SYSTEM_FONT_TEXT = "fonts/AdwaitaSans.ttf";
constexpr auto* SYSTEM_FONT_MONO = "fonts/AdwaitaMono.ttf";
constexpr auto* SYSTEM_FONT_EMOJI = "fonts/NotoEmoji.ttf";
constexpr auto* SYSTEM_FONT_ICONS = "fonts/MaterialSymbolsRounded.ttf";

/** @return the font of the assets, e.g. SYSTEM_FONT_TEXT, or nullptr when it isn't a remote asset */
const RemoteAsset* findSystemFontFile(const char* assetPath);

/** @return the remote assets that are fonts */
size_t getSystemFontFileCount();
const RemoteAsset& getSystemFontFile(size_t index);

/** @return where the downloaded file is stored, or an empty string when there is no data path */
::std::string getSystemFontFilePath(const RemoteAsset& asset);

/** @return true when the file is downloaded: it exists and has its size. Reads files. */
bool isSystemFontFileDownloaded(const RemoteAsset& asset);

/** @return true when the file is downloaded or embedded in the firmware. Reads files. */
bool isSystemFontFileAvailable(const RemoteAsset& asset);

/** @return true when every system font that the fonts of another size are made from is available. Reads files. */
bool areSystemFontFilesAvailable();

/** Downloads the file from the CDN and checks it. Blocks. Errors like cdn::downloadVerified(). */
error_t downloadSystemFontFile(const RemoteAsset& asset, TaskEventGroup* events, uint32_t stopBits);

bool deleteSystemFontFile(const RemoteAsset& asset);

/** Deletes downloaded files that the firmware doesn't use, e.g. the versions of an older firmware */
void deleteStaleSystemFontFiles();

}
