#pragma once

#include <Tactility/app/TileGrid.h>

#include <app/manifest.h>

#include <cstdint>
#include <vector>

namespace tt::app::launcher {

/** What the tile interactions of a mode can act on */
struct LauncherHost {
    /** The launcher app instance, for dialogs */
    uint32_t appInstanceId;
    /** Rebuilds the grid when it has widgets. Takes the LVGL lock, so it can be called from any task. */
    void (*requestRepopulate)(void* context, bool keepSelection);
    void* context;
};

/** The content of the launcher grid and its tile interactions */
struct LauncherMode {
    /** Represents this mode on the button that switches to it */
    const char* buttonIcon;
    /** The look of the tiles */
    LvglTileGridStyle tileStyle;
    /** The tile icon colour for themes that aren't monochrome */
    LvglTileGridIconColor iconColor;
    /** Returns the items in display order */
    std::vector<TileGridItem> (*collect)();
    /** Optional */
    void (*onLongPressed)(const LauncherHost& host, const LvglTileGridItem& item);
    /** Optional */
    void (*onKey)(const LauncherHost& host, lv_obj_t* grid, const LvglTileGridItem& item, uint32_t key);
};

/**
 * Runs work that rasterizes SVG images on a temporary task and waits until it is done. The task has a large stack in
 * external RAM, so the work must not do file operations.
 * @return false when the task can't be started, and the work didn't run
 */
bool runOnRasterizerTask(void (*work)(void* context), void* context);

/** Reads the favourites from their file into memory. File operation, see <tactility/file_ops.h>. */
void loadFavourites(void* context);

/**
 * Rasterizes the icon.svg of every installed package into memory, and reads the translated names of their apps (see
 * <Tactility/i18n/AppNames.h>). File operation, see <tactility/file_ops.h>.
 */
void loadPackageIcons(void* context);

/** Rasterizes the icons of the settings apps into memory, once. File operation, see <tactility/file_ops.h>. */
void loadSettingsIcons(void* context);

/**
 * Frees the icon images that a load replaced. Call it only when no tile shows them anymore:
 * after the grid deleted its tiles, or when it has no widgets. Runs on any task.
 */
void releaseRetiredAppIcons();
void releaseRetiredSettingsIcons();

/** @return true after loadSettingsIcons() ran */
bool areSettingsIconsLoaded();

/** @return false when the app icons were rasterized for another theme (mono or colour) than the current one */
bool areAppIconsCurrent();

/** @return false when the settings icons are not loaded, or were rasterized for another theme than the current one */
bool areSettingsIconsCurrent();

/**
 * The icon of apps that have none. Available after loadPackageIcons() ran, nullptr before.
 * @param[out] recolor true when the icon is single colour and should be painted in the theme's icon colour
 */
const lv_image_dsc_t* defaultAppIcon(bool* recolor);

/**
 * Rasterizes the icon of an app: the icon of its package, the built-in icon, or the default one. Reads files, so it must not
 * be called on the LVGL thread.
 * @param[out] recolor true when the icon is single colour and should be painted in the theme's icon colour
 * @return the image, to be freed with lv_draw_buf_destroy(), or nullptr when it can't be rasterized
 */
lv_draw_buf_t* rasterizeAppIcon(const char* appId, uint32_t size, bool* recolor);

/** The loaded icon of a settings app, which is painted in the theme's icon colour, or nullptr when there is none. See loadSettingsIcons(). */
const lv_image_dsc_t* findSettingsIcon(const char* appId);

/**
 * Makes a smaller copy of a loaded icon of an app, or of the default icon. Doesn't read files.
 * Call with the LVGL lock held, as the icons that a load replaced are freed with that lock held.
 * @param[out] recolor true when the icon is single colour and should be painted in the theme's icon colour
 * @return the image, to be freed with lv_draw_buf_destroy(), or nullptr when no icons are loaded
 */
lv_draw_buf_t* copyAppIcon(const char* appId, uint32_t size, bool* recolor);

extern const LauncherMode APPS_MODE;
extern const LauncherMode SETTINGS_MODE;

}
