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
    { "tactility.audiosettings", { "audiosettings" } },
    { "tactility.btmanage", { "btmanage" } },
    { "tactility.btpeersettings", { "btpeersettings" } },
    { "tactility.camera", { "camera" } },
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
    { "tactility.standbysettings", { "standbysettings" } },
    { "tactility.systeminfo", { "systeminfo" } },
    { "tactility.terminal", { "terminal" } },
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

/** The standby screen is shown by a service */
constexpr const char* PERMANENT_DOMAINS[] = { "standbysettings" };

struct OpenDomain {
    char name[32];
    L10nDomain* domain;
    /** The apps that use it, or a permanent domain. A domain without users only has the catalogs of the firmware. */
    int users;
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

/** Opens a domain with the catalogs of the packs when @a withPacks is set. Reads files then. */
L10nDomain* open(const char* name, bool withPacks) {
    L10nDomain* domain = nullptr;
#ifdef TT_LANGUAGE_PACKS
    const std::string directory = withPacks ? getTranslationsDirectory(name) : std::string();
    if (localisation_domain_open(directory.empty() ? nullptr : directory.c_str(), &domain) != ERROR_NONE) {
        return nullptr;
    }
    addLanguageSetupCatalogs(domain, name);
#else
    (void)withPacks;
    if (localisation_domain_open(nullptr, &domain) != ERROR_NONE) {
        return nullptr;
    }
#endif
    return domain;
}

OpenDomain* find(Registry& state, const char* name) {
    for (auto& entry : state.domains) {
        if (strcmp(entry.name, name) == 0) {
            return &entry;
        }
    }
    return nullptr;
}

/** Opens the domain with the catalogs of the packs for one more user. Reads files. */
void acquire(const char* name) {
    auto& state = registry();
    mutex_lock(&state.mutex);
    OpenDomain* entry = find(state, name);
    if (entry != nullptr && entry->users > 0) {
        entry->users++;
        mutex_unlock(&state.mutex);
        return;
    }
    // Replaces the domain that only has the catalogs of the firmware
    L10nDomain* domain = open(name, true);
    if (domain == nullptr) {
        LOG_E(TAG, "Failed to open %s", name);
        mutex_unlock(&state.mutex);
        return;
    }
    if (entry != nullptr) {
        localisation_domain_close(entry->domain);
        entry->domain = domain;
        entry->users = 1;
    } else {
        OpenDomain created {};
        strncpy(created.name, name, sizeof(created.name) - 1);
        created.domain = domain;
        created.users = 1;
        state.domains.push_back(created);
    }
    mutex_unlock(&state.mutex);
}

/** Closes the domain when its last user is done, which frees its catalogs */
void release(const char* name) {
    auto& state = registry();
    mutex_lock(&state.mutex);
    OpenDomain* entry = find(state, name);
    if (entry != nullptr && entry->users > 0 && --entry->users == 0) {
        localisation_domain_close(entry->domain);
        state.domains.erase(state.domains.begin() + (entry - state.domains.data()));
    }
    mutex_unlock(&state.mutex);
}

void onAppTask(const char* appId, bool starting) {
    for (const auto& translation : APP_TRANSLATIONS) {
        if (strcmp(translation.appId, appId) != 0) {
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
    app_scheduler_set_task_hook(onAppTask);
}

L10nDomain* getAppDomain(const char* name) {
    auto& state = registry();
    mutex_lock(&state.mutex);
    OpenDomain* entry = find(state, name);
    if (entry == nullptr) {
        // Outside of the app: the catalogs of the firmware, which doesn't read files
        OpenDomain created {};
        strncpy(created.name, name, sizeof(created.name) - 1);
        created.domain = open(name, false);
        created.users = 0;
        state.domains.push_back(created);
        entry = &state.domains.back();
    }
    L10nDomain* domain = entry->domain;
    mutex_unlock(&state.mutex);
    return domain;
}

void reopenAppDomains() {
    auto& state = registry();
    mutex_lock(&state.mutex);
    for (auto& entry : state.domains) {
        L10nDomain* domain = open(entry.name, entry.users > 0);
        if (domain != nullptr) {
            localisation_domain_close(entry.domain);
            entry.domain = domain;
        }
    }
    mutex_unlock(&state.mutex);
}

}
