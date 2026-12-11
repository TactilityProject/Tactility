// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>


/** What a catalog list page has for an app */
struct AppHubCatalogEntry {
    std::string id;
    int32_t version_code = 0;
    std::string name;
    std::string short_description;
    /** False when the list says that the app has no icon. Without a statement, an app is assumed to have one. */
    bool has_icon = true;
    /** The index of the repository that the list came from */
    int32_t repository = 0;
};

/** What the details file of an app has on top of its catalog entry */
struct AppHubCatalogDetails {
    std::string version_name;
    std::string description;
    std::string target_sdk;
    std::vector<std::string> target_platforms;
    /** Device ids the app is restricted to. Empty means unrestricted. */
    std::vector<std::string> requires_device_id;
    /** RAM in megabytes the app needs. 0 means no requirement. */
    int32_t requires_ram = 0;
    /** Path of the package, relative to the catalog's base URL */
    std::string file;
};

/**
 * The catalog isn't kept in memory. The pages of the downloaded list are converted into a catalog file with one line per app,
 * which is read one entry at a time.
 */

/** @return true to add the entry to the catalog */
using AppHubCatalogAccept = bool (*)(const AppHubCatalogEntry& entry, void* context);

/**
 * Convert a page of the list of this device's platform and append its apps to a catalog file
 * @param[in] json_path the list page
 * @param[in] catalog_path the catalog file to append to, which is created when it doesn't exist
 * @param[out] page_count the number of pages of the list
 * @param[in] repository the index of the repository that the list is from, which is stored with each entry
 * @param[in] accept decides per entry whether it is added, or NULL to add all
 * @return false when the JSON is invalid or the catalog file can't be written
 */
bool app_hub_catalog_append_page(const char* json_path, const char* catalog_path, int32_t& page_count, int32_t repository = 0, AppHubCatalogAccept accept = nullptr, void* context = nullptr);

/**
 * Read which translated lists a repository has, from a page of its untranslated list
 * @param[out] locales the locales of the translated lists, empty when there are none
 * @return false when the JSON is invalid
 */
bool app_hub_catalog_read_locales(const char* json_path, std::vector<std::string>& locales);

/**
 * Pick the translated list for a locale
 * @param[in] locales the locales of the translated lists
 * @param[in] locale the locale of the device, e.g. "de-DE"
 * @return the locale ("de-DE"), else its language ("de"), else an empty string for the untranslated list
 */
std::string app_hub_catalog_pick_locale(const std::vector<std::string>& locales, const char* locale);

/**
 * Read the details file of an app
 * @param[in] locale the locale to translate the description to, when the details have a translation for it or its language, or NULL
 * @return false when the JSON is invalid
 */
bool app_hub_catalog_read_details(const char* json_path, AppHubCatalogDetails& details, const char* locale = nullptr);

/** @return true to continue, false to stop */
using AppHubCatalogVisitor = bool (*)(const AppHubCatalogEntry& entry, void* context);

/**
 * Visit the entries of a catalog file in order
 * @return false when the file can't be read or is malformed
 */
bool app_hub_catalog_for_each(const char* catalog_path, AppHubCatalogVisitor visitor, void* context);

/**
 * @param[out] entry the entry with the id
 * @return false when the entry isn't in the catalog file
 */
bool app_hub_catalog_find(const char* catalog_path, const char* id, AppHubCatalogEntry& entry);

/** @return the platform name of this device in the catalog's target platforms, e.g. "esp32s3" or "linux-x86_64" */
const char* app_hub_catalog_get_platform();

/** @return true when this device can install and run the entry's app (target platform, device and RAM requirements) */
bool app_hub_catalog_is_compatible(const AppHubCatalogDetails& details);

/** @return the PEM text of the certificate that verifies the official repository's server, or an empty string when it isn't configured */
const char* app_hub_catalog_get_certificate();

/**
 * The folder of the catalog for a firmware version, relative to the base URL of a repository (see ADR 0023).
 * Releases read the stable catalog, and beta, develop and snapshot builds the beta catalog.
 * The folder is named after the major version, or the major and minor version before 1.0.0, because those break compatibility.
 * @param[in] version e.g. 2.1.0, 0.8.0-beta.2 or 0.8.0-dev
 * @return e.g. "stable/2" or "beta/0.8"
 */
std::string app_hub_catalog_get_catalog_folder(const std::string& version);

/** @return the base URL of the official repository */
const char* app_hub_catalog_get_official_url();

/**
 * @param[in] base_url the base URL of a repository, without a trailing slash
 * @param[in] locale a locale from app_hub_catalog_pick_locale() for the translated list, or an empty string
 * @return the URL of a page of the catalog list with the apps for this device's platform, numbered from 1
 */
std::string app_hub_catalog_get_page_url(const std::string& base_url, int32_t page, const std::string& locale = "");

/** @return the URL of a file that the catalog links to, e.g. a list page, details file, icon or package */
std::string app_hub_catalog_get_download_url(const std::string& base_url, const std::string& file);

/** @return the name of the details file of an app */
std::string app_hub_catalog_get_details_file(const std::string& id);

/** @return the name of the icon file of a version of an app */
std::string app_hub_catalog_get_icon_file(const std::string& id, int32_t version_code, bool mono);
