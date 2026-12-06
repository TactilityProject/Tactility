// The names of the built-in apps
#define L10N_APP "apps"
#include <Tactility/i18n/AppDomain.h>

#include <Tactility/i18n/AppNames.h>

#include <app/manager.h>
#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/paths.h>
#include <localisation/localisation.h>

#include <tactility/Memory.hpp>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>

#include <cstring>
#include <utility>
#include <vector>

namespace {

// Outside of tt::i18n, where getAppDomain() of AppDomain.h would be hidden by tt::i18n::getAppDomain()
const char* translateBuiltInAppName(const char* name) {
    return tr(name);
}

}

namespace tt::i18n {

namespace {

constexpr auto* TAG = "AppNames";

// Fits every locale tag, see localisation_set_locale()
constexpr size_t LOCALE_SIZE = 16;

struct AppName {
    std::string appId;
    std::string name;
};

// Written by loadAppNames() on the file operations task, read on the LVGL thread
struct AppNames {
    Mutex mutex;
    std::vector<AppName> names;
    // The locale the names were read for, empty before they were read
    std::string locale;

    AppNames() { mutex_construct(&mutex); }
};

AppNames& appNames() {
    static AppNames* instance = newObject<AppNames>();
    check(instance != nullptr);
    return *instance;
}

bool getLocale(char (&locale)[LOCALE_SIZE]) {
    return localisation_get_locale(locale, sizeof(locale)) == ERROR_NONE;
}

struct PackageAppIds {
    std::vector<std::string> appIds;
};

void collectPackage(const AppPackage* package, void* context) {
    auto* packages = static_cast<std::vector<PackageAppIds>*>(context);
    PackageAppIds collected;
    for (size_t i = 0; i < package->app_id_count; i++) {
        collected.appIds.emplace_back(package->app_ids[i]);
    }
    packages->push_back(std::move(collected));
}

} // namespace

void loadAppNames() {
    char locale[LOCALE_SIZE];
    if (!getLocale(locale)) {
        LOG_E(TAG, "Failed to get the locale");
        return;
    }

    std::vector<PackageAppIds> packages;
    app_manager_for_each_package(collectPackage, &packages);

    std::vector<AppName> loaded;
    for (const auto& package : packages) {
        // The apps of a package share its directory
        if (package.appIds.empty()) continue;
        char installPath[256];
        if (app_paths_get_install_directory(package.appIds.front().c_str(), installPath, sizeof(installPath)) != ERROR_NONE) continue;
        const std::string manifestPath = std::string(installPath) + "/manifest.properties";
        for (const auto& appId : package.appIds) {
            char name[APP_MANIFEST_NAME_LENGTH + 1];
            const error_t result = app_package_manifest_get_localised_name(manifestPath.c_str(), appId.c_str(), locale, name, sizeof(name));
            if (result == ERROR_NONE) {
                loaded.push_back({ appId, name });
            } else if (result != ERROR_NOT_FOUND) {
                // The untranslated name is shown instead
                LOG_W(TAG, "Invalid translated name of %s", appId.c_str());
            }
        }
    }

    auto& state = appNames();
    mutex_lock(&state.mutex);
    state.names = std::move(loaded);
    state.locale = locale;
    mutex_unlock(&state.mutex);
}

bool areAppNamesCurrent() {
    char locale[LOCALE_SIZE];
    if (!getLocale(locale)) return true;
    auto& state = appNames();
    mutex_lock(&state.mutex);
    const bool current = state.locale == locale;
    mutex_unlock(&state.mutex);
    return current;
}

std::string getTranslatedAppName(const char* appId) {
    auto& state = appNames();
    std::string name;
    mutex_lock(&state.mutex);
    for (const auto& entry : state.names) {
        if (entry.appId == appId) {
            name = entry.name;
            break;
        }
    }
    mutex_unlock(&state.mutex);
    return name;
}

std::string getAppName(const ::AppManifest& manifest) {
    if (manifest.location.type == APP_LOCATION_MEMORY) {
        return translateBuiltInAppName(manifest.name);
    }
    // Apps from packages translate their names in their manifest
    std::string translated = getTranslatedAppName(manifest.id);
    return translated.empty() ? std::string(manifest.name) : translated;
}

}
