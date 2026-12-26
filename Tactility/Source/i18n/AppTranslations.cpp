#include <Tactility/i18n/AppTranslations.h>

#include <Tactility/i18n/LanguagePack.h>

#include <app/scheduler.h>

#include <tactility/Allocator.hpp>
#include <tactility/Memory.hpp>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>

#include <cstring>
#include <string>
#include <vector>

namespace tt::i18n {

namespace {

constexpr auto* TAG = "AppTranslations";

constexpr AppTranslation APP_TRANSLATIONS[] = {
    { "shutdown", { "shutdown" } },
    { "tactility.addgps", { "addgps" } },
    { "tactility.appearance", { "appearancesettings" } },
    { "tactility.apphub", { "apphub" } },
    { "tactility.apphubdetails", { "apphubdetails" } },
    { "tactility.btmanage", { "btmanage" } },
    { "tactility.btpeersettings", { "btpeersettings" } },
    { "tactility.development", { "development", "developmentprompt" } },
    { "tactility.display", { "display" } },
    { "tactility.files", { "files" } },
    { "tactility.fileselection", { "fileselection" } },
    { "tactility.fontsettings", { "fontsettings" } },
    { "tactility.grovesettings", { "grovesettings" } },
    { "tactility.i2cscanner", { "i2cscanner" } },
    { "tactility.imageviewer", { "imageviewer" } },
    { "tactility.kernelsettings", { "kernelsettings" } },
    { "tactility.keyboardsettings", { "keyboard" } },
    { "tactility.languagesettings", { "languagesettings" } },
    { "tactility.launcher", { "apps" } },
    { "tactility.ledstripsettings", { "ledstripsettings" } },
    { "tactility.locationsettings", { "locationsettings" } },
    { "tactility.mesh", { "mesh" } },
    { "tactility.meshsettings", { "meshsettings" } },
    { "tactility.notes", { "notes" } },
    { "tactility.notificationsettings", { "notificationsettings" } },
    { "tactility.power", { "power" } },
    { "tactility.qrcode", { "qrcode" } },
    { "tactility.selectiondialog", { "selectiondialog" } },
    { "tactility.setup", { "setup", "timezone" } },
    { "tactility.softwaresettings", { "softwaresettings" } },
    { "tactility.soundsettings", { "soundsettings" } },
    { "tactility.standbysettings", { "standbysettings" } },
    { "tactility.systeminfo", { "systeminfo" } },
    { "tactility.terminal", { "terminal" } },
    { "tactility.terminalsettings", { "terminalsettings" } },
    { "tactility.timedatesettings", { "timedatesettings" } },
    { "tactility.timezone", { "timezone" } },
    { "tactility.touchcalibration", { "touchcalibration" } },
    { "tactility.trackballsettings", { "trackball" } },
    { "tactility.usbsettings", { "usbsettings" } },
    { "tactility.vibrationsettings", { "vibrationsettings" } },
    { "tactility.wifiapsettings", { "wifiapsettings" } },
    { "tactility.wificonnect", { "wificonnect" } },
    { "tactility.wifimanage", { "wifimanage" } },
};

/** The standby screen is shown by a service, the names of the built-in apps by notifications */
constexpr const char* PERMANENT_DOMAINS[] = { "standbysettings", "apps" };

/**
 * A domain is never closed, so a pointer that getAppDomain() returned stays valid while other tasks use it. Without users it
 * only has the catalogs of the firmware: its catalog file is unloaded, which frees its memory.
 */
struct OpenDomain {
    char name[32];
    L10nDomain* domain;
    /** The apps that use it, or a permanent domain */
    int users;
    /** The catalog of the packs was unloaded, but kept for the strings of the app that ended */
    bool retiredPending;
};

struct Registry {
    Mutex mutex;
    std::vector<OpenDomain, tt::OptExternalAllocator<OpenDomain>> domains;
};

Registry& registry() {
    static Registry* instance = [] {
        auto* result = tt::newObject<Registry>();
        check(result != nullptr);
        mutex_construct(&result->mutex);
        return result;
    }();
    return *instance;
}

/** Opens a domain with the catalogs of the firmware */
L10nDomain* open(const char* name) {
    L10nDomain* domain = nullptr;
    if (localisation_domain_open(nullptr, &domain) != ERROR_NONE) {
        return nullptr;
    }
#ifdef TT_LANGUAGE_PACKS
    addLanguageSetupCatalogs(domain, name);
#else
    (void)name;
#endif
    return domain;
}

/** Sets whether the domain reads the catalogs of the packs. Reads a file when it does. */
void setPacksLoaded(OpenDomain& entry, bool loaded) {
#ifdef TT_LANGUAGE_PACKS
    const std::string directory = loaded ? getTranslationsDirectory(entry.name) : std::string();
    if (localisation_domain_set_directory(entry.domain, directory.empty() ? nullptr : directory.c_str()) != ERROR_NONE) {
        LOG_E(TAG, "Failed to load the catalogs of %s", entry.name);
    }
#else
    (void)entry;
    (void)loaded;
#endif
}

/** @return the entry of the domain, which is created when it doesn't exist. Requires the mutex. */
OpenDomain* findOrCreate(Registry& state, const char* name) {
    for (auto& entry : state.domains) {
        if (strcmp(entry.name, name) == 0) {
            return &entry;
        }
    }
    L10nDomain* domain = open(name);
    if (domain == nullptr) {
        LOG_E(TAG, "Failed to open %s", name);
        return nullptr;
    }
    OpenDomain created {};
    strncpy(created.name, name, sizeof(created.name) - 1);
    created.domain = domain;
    created.users = 0;
    state.domains.push_back(created);
    return &state.domains.back();
}

/**
 * Frees the catalogs that were unloaded when the last app of a domain ended, when another app starts or ends after that,
 * by when their strings aren't in use anymore. Requires the mutex.
 */
void freeRetiredCatalogs(Registry& state) {
    for (auto& entry : state.domains) {
        if (entry.retiredPending) {
            entry.retiredPending = false;
            localisation_domain_free_retired(entry.domain);
        }
    }
}

/** Loads the catalogs of the packs for one more user. Reads files. */
void acquire(const char* name) {
    auto& state = registry();
    mutex_lock(&state.mutex);
    OpenDomain* entry = findOrCreate(state, name);
    if (entry != nullptr && entry->users++ == 0) {
        setPacksLoaded(*entry, true);
    }
    mutex_unlock(&state.mutex);
}

/** Unloads the catalogs of the packs when the last user is done, which frees their memory */
void release(const char* name) {
    auto& state = registry();
    mutex_lock(&state.mutex);
    for (auto& entry : state.domains) {
        if (strcmp(entry.name, name) == 0 && entry.users > 0 && --entry.users == 0) {
            setPacksLoaded(entry, false);
            entry.retiredPending = true;
        }
    }
    mutex_unlock(&state.mutex);
}

void onAppInstance(const AppInstanceInfo* info, AppInstancePhase phase) {
    if (phase != APP_INSTANCE_PHASE_STARTING && phase != APP_INSTANCE_PHASE_ENDED) {
        return;
    }
    const bool starting = phase == APP_INSTANCE_PHASE_STARTING;
    // Before the domains of this app change, so the catalogs that this app unloads stay until the next app starts or ends
    auto& state = registry();
    mutex_lock(&state.mutex);
    freeRetiredCatalogs(state);
    mutex_unlock(&state.mutex);
    for (const auto& translation : APP_TRANSLATIONS) {
        if (strcmp(translation.appId, info->app_id) != 0) {
            continue;
        }
        for (const char* domain : translation.domains) {
            if (domain == nullptr) {
                break;
            }
            if (starting) {
                acquire(domain);
            } else {
                release(domain);
            }
        }
    }
}

}

const AppTranslation* getAppTranslations(size_t& count) {
    count = sizeof(APP_TRANSLATIONS) / sizeof(APP_TRANSLATIONS[0]);
    return APP_TRANSLATIONS;
}

const char* const* getPermanentDomains(size_t& count) {
    count = sizeof(PERMANENT_DOMAINS) / sizeof(PERMANENT_DOMAINS[0]);
    return PERMANENT_DOMAINS;
}

void initAppTranslations() {
    for (const char* domain : PERMANENT_DOMAINS) {
        acquire(domain);
    }
    check(app_scheduler_add_listener(onAppInstance) == ERROR_NONE);
}

L10nDomain* getAppDomain(const char* name) {
    auto& state = registry();
    mutex_lock(&state.mutex);
    // Outside of the app: the catalogs of the firmware, which doesn't read files
    OpenDomain* entry = findOrCreate(state, name);
    L10nDomain* domain = entry != nullptr ? entry->domain : nullptr;
    mutex_unlock(&state.mutex);
    return domain;
}

void refreshAppDomains() {
    auto& state = registry();
    mutex_lock(&state.mutex);
    for (auto& entry : state.domains) {
        if (entry.users > 0) {
            setPacksLoaded(entry, true);
        }
    }
    mutex_unlock(&state.mutex);
}

void reopenAppDomains() {
#ifdef TT_LANGUAGE_PACKS
    auto& state = registry();
    mutex_lock(&state.mutex);
    for (auto& entry : state.domains) {
        addLanguageSetupCatalogs(entry.domain, entry.name);
    }
    mutex_unlock(&state.mutex);
#endif
}

}
