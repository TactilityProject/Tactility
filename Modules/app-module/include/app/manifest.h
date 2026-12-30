// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "location.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Character count, excluding null terminator
#define APP_MANIFEST_ID_LENGTH 32

/** Fixed-capacity buffer for an AppManifest::id value. Always NUL-terminated. */
typedef char AppId[APP_MANIFEST_ID_LENGTH + 1];

// Character count, excluding null terminator
#define APP_MANIFEST_NAME_LENGTH 32

// Character count, excluding null terminator
#define APP_FILE_EXTENSION_LENGTH 15

/** Broad classification of an app, used for grouping/launcher presentation. */
enum AppCategory {
    APP_CATEGORY_SYSTEM,
    APP_CATEGORY_SETTINGS,
    APP_CATEGORY_USER,
};

/** The group of an app in the start menu: one of APP_MENU_CATEGORY_*. Values that the firmware doesn't know count as APP_MENU_CATEGORY_OTHER. */
typedef uint8_t AppMenuCategory;

#define APP_MENU_CATEGORY_OTHER 0
#define APP_MENU_CATEGORY_GAMES 1
#define APP_MENU_CATEGORY_INTERNET 2
#define APP_MENU_CATEGORY_MEDIA 3
#define APP_MENU_CATEGORY_PRODUCTIVITY 4
#define APP_MENU_CATEGORY_TOOLS 5
#define APP_MENU_CATEGORY_DEVELOPMENT 6
#define APP_MENU_CATEGORY_SYSTEM 7
#define APP_MENU_CATEGORY_ELECTRONICS 8

/** Bit flags for AppManifest::flags. */
enum AppManifestFlags {
    /** Excluded from generic app-browsing UIs (e.g. Launcher, Settings) and from shell commands */
    APP_MANIFEST_FLAG_HIDDEN = 1 << 0,
    /** No window-manager dependency. Safe to start from a context with no GUI available. Listed as a shell command instead of in the Launcher. */
    APP_MANIFEST_FLAG_HEADLESS = 1 << 1,
    /**
     * When the app's main task ends, release what its binary leaked: tasks are deleted after a grace period,
     * then files and directories are closed and memory is freed.
     * Only covers calls made by a loaded binary (not APP_LOCATION_MEMORY apps), and not sockets, dup() or LVGL objects.
     * Must not be used by an app that hands ownership of memory, files or tasks to the system, as they would be released twice.
     */
    APP_MANIFEST_FLAG_CLEANUP = 1 << 2,
    /**
     * When the user opens the app while it is running, e.g. from the Launcher, its window is shown instead of starting another instance.
     * Shell commands and other apps still start another instance.
     * For apps that hold a radio, port or audio device, or that show one set of data.
     */
    APP_MANIFEST_FLAG_SINGLE_INSTANCE = 1 << 3,
};

/** Largest stack depth (in words) an app may request. Keeps `depth * sizeof(StackType_t)` safely
 * bounded and stops one app from claiming an unreasonable share of available RAM.
 * A depth beyond must be rejected outright.
 * Was last increased because of recursive-descent shell interpreter. */
#define APP_STACK_SIZE_MAX 65535

struct AppStackConfig {
    /** Stack depth (in words, matching FreeRTOS's configSTACK_DEPTH_TYPE) for this app's task.
     * 0 uses the scheduler's default. Must not exceed APP_STACK_SIZE_MAX. */
    uint16_t depth;
    /** Desired memory capability.
     * 0 means default.
     * Combine one or more of \a MemoryCapability from <tactility/memory.h> with a bitwise OR.*/
    uint16_t desired_memory_capability;
};

/** Describes a registrable app. One manifest exists per app id. */
struct AppManifest {
    /** Unique app identifier. Must be NULL-terminated. */
    AppId id;
    /** Human-readable name. Must be NULL-terminated. */
    char name[APP_MANIFEST_NAME_LENGTH + 1];
    enum AppCategory category;
    /** The path of an installed app stays valid after an update or uninstall. */
    struct AppLocation location;
    /** Bitmask of AppManifestFlags. Most apps should leave this 0. */
    uint8_t flags;
    /** Stack allocation config for this app's task. */
    struct AppStackConfig stack;
    /** APP_MENU_CATEGORY_OTHER by default */
    AppMenuCategory menu_category;
};

bool app_manifest_id_is_valid(const char* id);
bool app_manifest_name_is_valid(const char* name);
/**
 * Validates a translated name, see app_package_manifest_get_localised_name(). Unlike the untranslated name it may have
 * any character: well-formed UTF-8 without control characters, 1 to APP_MANIFEST_NAME_LENGTH bytes.
 */
bool app_manifest_localised_name_is_valid(const char* name);
bool app_manifest_stack_size_is_valid(const char* value);

#ifdef __cplusplus
}
#endif
