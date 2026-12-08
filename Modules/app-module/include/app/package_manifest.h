// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/manifest.h>

#include <tactility/error.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PACKAGE_MANIFEST_TARGET_SDK_LENGTH 16
#define PACKAGE_MANIFEST_ID_LENGTH 32
#define PACKAGE_MANIFEST_VERSION_NAME_LENGTH 16
#define PACKAGE_MANIFEST_REQUIRES_DEVICE_ID_LENGTH 64
#define PACKAGE_MANIFEST_TARGET_PLATFORMS_LENGTH 64

/** Fixed-capacity buffer for a PackageManifest::id value - always NUL-terminated. */
typedef char PackageId[PACKAGE_MANIFEST_ID_LENGTH + 1];

/** Character count, excluding null terminator, for AppManifestBinding::binary. */
#define APP_MANIFEST_BINARY_LENGTH 31

/** Character count, excluding null terminator, for AppManifestBinding::extensions. */
#define APP_MANIFEST_EXTENSIONS_LENGTH 63

/** Largest number of AppManifest entries package_manifest_parse() can produce from a single
 * manifest.properties file. */
#define PACKAGE_MANIFEST_MAX_APP_MANIFESTS 32

/** A package-level manifest.properties: SDK/version metadata that applies to the whole package,
 * not to any one of its (possibly several) apps. Not kept in memory at runtime - only used to
 * create and cache the AppManifest(s) it describes. */
struct PackageManifest {
    /**
     * The package identifier (e.g. the install directory name). Distinct from any of its own
     * AppManifest ids.
     * Must be NULL-terminated.
     */
    PackageId id;

    /**
     * The package version as it is displayed to the user (e.g. "1.2.0")
     * Must be NULL-terminated.
     */
    char version_name[PACKAGE_MANIFEST_VERSION_NAME_LENGTH + 1];

    /** The package's technical version (must be incremented with new releases). */
    uint64_t version_code;

    /**
     * The SDK version that was used to compile this package. (e.g. "0.6.0")
     * Must be NULL-terminated.
     */
    char target_sdk[PACKAGE_MANIFEST_TARGET_SDK_LENGTH + 1];

    /**
     * Comma-separated list of the platforms the package has binaries for (e.g. "esp32,esp32s3"),
     * matching the folder names under bin/. Empty means unspecified, and is accepted on every platform.
     * Must be NULL-terminated.
     */
    char target_platforms[PACKAGE_MANIFEST_TARGET_PLATFORMS_LENGTH + 1];

    /**
     * Comma-separated list of device ids the package is restricted to (e.g. "m5stack-tab5"),
     * matching the folder names under Devices/. Empty means unrestricted.
     * Must be NULL-terminated.
     */
    char requires_device_id[PACKAGE_MANIFEST_REQUIRES_DEVICE_ID_LENGTH + 1];

    /** RAM in megabytes (1024 * 1024 bytes) the package needs to run ("requires.ram", e.g. "2M"). 0 means no requirement. */
    uint8_t requires_ram;

    /** How many AppManifest entries this package's manifest.properties declared. */
    uint32_t app_manifest_count;
};

/** The part of a PackageManifest that is kept in memory for every installed package. */
struct PackageSummary {
    /** The package identifier, see PackageManifest::id. */
    PackageId id;
    /** The package version as it is displayed to the user, see PackageManifest::version_name. */
    char version_name[PACKAGE_MANIFEST_VERSION_NAME_LENGTH + 1];
    /** The package's technical version, see PackageManifest::version_code. */
    uint64_t version_code;
};

/** Pairs a parsed AppManifest with the filename (without extension) it installs as under
 * bin/<platform>/ - e.g. "main" resolves to bin/linux-x86_64/main.so. Not kept anywhere at
 * runtime - same lifetime as PackageManifest, only used to hand parse results to the installer/
 * scanner, which resolve `binary` into AppManifest::location::location. */
struct AppManifestBinding {
    struct AppManifest manifest;
    char binary[APP_MANIFEST_BINARY_LENGTH + 1];
    /** Comma-separated file extensions (without dots) that the app opens. Empty when there are none. */
    char extensions[APP_MANIFEST_EXTENSIONS_LENGTH + 1];
};

/**
 * Parses a manifest.properties file at @a path (flat dot-notation, e.g. "app.id=...") into
 * @a out_package and @a out_bindings.
 * @param[out] out_bindings written with up to @a bindings_capacity entries (see
 * PackageManifest::app_manifest_count for how many)
 * @param[in] bindings_capacity the capacity of @a out_bindings
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND the file doesn't exist / couldn't be opened
 * @retval ERROR_INVALID_ARGUMENT the file isn't a valid manifest, or a field's value doesn't fit
 * its fixed-size buffer
 * @retval ERROR_BUFFER_OVERFLOW the manifest declares more apps than @a bindings_capacity
 */
error_t app_package_manifest_parse(const char* path, struct PackageManifest* out_package, struct AppManifestBinding* out_bindings, size_t bindings_capacity);

/**
 * Reads the translated name of an app from a manifest.properties. A translation is optional, and older firmware ignores it:
 * "app.<index>.name.<locale>" (e.g. "app.0.name.de-DE"), else "app.<index>.name.<language>" (e.g. "app.0.name.de").
 * Only manifest.version 0.3 has translated names. Reads the file.
 * @param[in] path the manifest.properties
 * @param[in] app_id the id of one of the apps of the package
 * @param[in] locale a language tag like "de-DE"
 * @param[out] out_name the name, see app_manifest_localised_name_is_valid()
 * @param[in] out_name_size the size of @a out_name, at least APP_MANIFEST_NAME_LENGTH + 1 to fit every valid name
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND the file can't be read, it has no such app, or the name has no translation for the locale
 * @retval ERROR_INVALID_ARGUMENT the translation is invalid
 * @retval ERROR_BUFFER_OVERFLOW the translation doesn't fit @a out_name
 */
error_t app_package_manifest_get_localised_name(const char* path, const char* app_id, const char* locale, char* out_name, size_t out_name_size);

/**
 * @return true if this device can run the package: its platform is listed in target_platforms (or that is empty),
 * target_sdk (when set) has the major version of this firmware (major and minor before 1.0.0) and isn't newer, it is listed in requires_device_id (or that is empty),
 * and its total RAM (internal plus external) is at least requires_ram megabytes
 */
bool app_package_manifest_is_compatible(const struct PackageManifest* const manifest);

/**
 * An app built for a newer SDK can use APIs this firmware doesn't have, and one built for an older major version
 * (minor before 1.0.0) can use APIs that changed (ADR 0023).
 * @param[in] target_sdk the SDK version that the app was built with, empty when unknown
 * @return true if @a target_sdk is empty, or has the major version of this firmware (major and minor before 1.0.0)
 * and isn't newer. The patch version is ignored.
 */
bool app_package_manifest_is_sdk_compatible(const char* target_sdk);

#ifdef __cplusplus
}
#endif
