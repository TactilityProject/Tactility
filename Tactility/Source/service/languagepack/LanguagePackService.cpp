// SPDX-License-Identifier: Apache-2.0
#include <Tactility/i18n/LanguagePack.h>

#ifdef TT_LANGUAGE_PACKS

#include <Tactility/app/setup/Setup.h>
#include <Tactility/app/shutdown/Shutdown.h>
#include <Tactility/i18n/LanguageSwitch.h>
#include <Tactility/i18n/Localisation.h>
#include <Tactility/lvgl/FontCache.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/settings/Language.h>
#include <Tactility/settings/SystemSettings.h>

#include <app/manager.h>
#include <app/start.h>
#include <localisation/localisation.h>
#include <notification/notification.h>
#include <service/manifest.h>

#include <tactility/Memory.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/drivers/wifi.h>
#include <tactility/log.h>
#include <tactility/safe_mode.h>
#include <tactility/event.h>
#include <tactility/system_event.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace tt::service::languagepack {

extern const ::ServiceManifest manifest;

namespace {

constexpr auto* TAG = "LanguagePackService";
constexpr auto* SERVICE_ID = "tactility.languagepack";
constexpr auto* WIFI_APP_ID = "tactility.wifimanage";
/** The built-in catalogs of the notification texts, see SETUP_CATALOGS of Buildscripts/languages.py */
constexpr auto* SETUP_DOMAIN = "languagepack";
/** Downloading over TLS and generating fonts need a large stack */
constexpr size_t WORKER_STACK_SIZE = 8192;
constexpr size_t ACTION_STACK_SIZE = 3072;
/** The notification shows the progress in steps of this many percent */
constexpr int32_t PROGRESS_STEP = 10;

enum class Phase {
    /** Waits for a network connection */
    Waiting,
    Downloading,
    PreparingFonts,
    /** Installed, a restart applies it */
    Done,
    /** The download failed, a tap or the next connection retries */
    Failed,
};

struct State {
    settings::Language language = settings::Language::en_US;
    char locale[16] {};
    /** Whether the language was shown with an outdated pack, of which the catalogs only change with a restart */
    bool hadUsablePack = false;
    L10nDomain* domain = nullptr;
    uint32_t notificationId = 0;
    Phase phase = Phase::Waiting;
    int32_t shownProgress = -1;
    Thread* worker = nullptr;
    bool workerRunning = false;
    TaskEventGroup events {};
    uint32_t cancelBit = 0;
    /** Set when the service stops, after which no worker starts */
    bool stopping = false;
};

struct GlobalMutex {
    Mutex handle {};
    GlobalMutex() { mutex_construct(&handle); }
    ~GlobalMutex() { mutex_destruct(&handle); }
};

GlobalMutex globalMutex;

void lock() { mutex_lock(&globalMutex.handle); }
void unlock() { mutex_unlock(&globalMutex.handle); }

/** Exists while the service is started and the saved language needs a pack, guarded by the global lock */
State* state = nullptr;

/** The text in the saved language, from the catalogs that the firmware has for it */
const char* text(const State& current, const char* msgid) {
    return localisation_get_for_locale(current.domain, current.locale, msgid);
}

bool isNetworkConnected() {
#ifdef ESP_PLATFORM
    WifiStationState stationState = WIFI_STATION_STATE_DISCONNECTED;
    Device* wifiDevice = nullptr;
    if (device_get_first_by_type(&WIFI_TYPE, &wifiDevice) == ERROR_NONE) {
        wifi_get_station_state(wifiDevice, &stationState);
        device_put(wifiDevice);
    }
    return stationState == WIFI_STATION_STATE_CONNECTED;
#else
    // The simulator uses the network of its host
    return true;
#endif
}

// region Notification

void updateNotificationLocked(const ::std::string& message);

/** Shows the message of the phase. Requires the global lock. */
void updateNotificationLocked(int32_t progress = -1) {
    ::std::string message;
    switch (state->phase) {
        case Phase::Waiting:
            message = text(*state, "Connect to Wi-Fi to download the language pack.");
            break;
        case Phase::Downloading:
            message = i18n::format(text(*state, "Downloading the language pack: {}%"), { ::std::to_string(progress < 0 ? 0 : progress) });
            break;
        case Phase::PreparingFonts:
            message = text(*state, "Preparing fonts...");
            break;
        case Phase::Done:
            message = text(*state, "The language pack is updated. Tap to restart.");
            break;
        case Phase::Failed:
            message = text(*state, "The language pack could not be downloaded. Tap to retry.");
            break;
    }
    updateNotificationLocked(message);
}

void dismissNotificationLocked() {
    if (state->notificationId != 0) {
        notification_dismiss(state->notificationId);
        state->notificationId = 0;
    }
}

void onNotificationAction(uint32_t id, void* data);

void updateNotificationLocked(const ::std::string& message) {
    const auto title = i18n::format(text(*state, "{} language pack"), { settings::getDisplayName(state->language, true) });
    NotificationContext context = notification_context_for_service(SERVICE_ID, message.c_str());
    notification_context_set_title(&context, title.c_str());
    notification_context_set_action(&context, onNotificationAction, nullptr);
    notification_context_set_sticky(&context, true);
    error_t error = state->notificationId != 0 ? notification_update(state->notificationId, &context, false) : ERROR_NOT_FOUND;
    if (error == ERROR_NOT_FOUND) {
        error = notification_send(&context, &state->notificationId);
    }
    if (error != ERROR_NONE) {
        notification_context_destroy(&context);
    }
}

// endregion

// region Worker

void setPhase(Phase phase) {
    lock();
    if (state != nullptr) {
        state->phase = phase;
        updateNotificationLocked();
    }
    unlock();
}

void onProgress(size_t done, size_t total) {
    const int32_t percent = total > 0 ? static_cast<int32_t>(static_cast<uint64_t>(done) * 100 / total) : 0;
    const int32_t step = percent / PROGRESS_STEP * PROGRESS_STEP;
    lock();
    if (state != nullptr && step != state->shownProgress) {
        state->shownProgress = step;
        updateNotificationLocked(step);
    }
    unlock();
}

/** @return whether @a language is still the saved one, which the user can change while the pack is downloaded */
bool isSavedLanguage(settings::Language language) {
    settings::SystemSettings settings;
    return settings::loadSystemSettings(settings) && settings.language == language;
}

/** The user picked another language: the pack stays installed, but the notification is no longer needed */
void endForOtherLanguage() {
    LOG_I(TAG, "Another language was picked");
    lock();
    if (state != nullptr) {
        dismissNotificationLocked();
        state->phase = Phase::Done;
        state->workerRunning = false;
    }
    unlock();
}

/** Downloads and installs the pack, and prepares its fonts, so the next start shows the language at once */
int32_t workerMain(void* /*context*/) {
    lock();
    State* current = state;
    current->shownProgress = -1;
    const settings::Language language = current->language;
    char locale[sizeof(current->locale)];
    memcpy(locale, current->locale, sizeof(locale));
    TaskEventGroup* events = &current->events;
    const uint32_t cancelBit = current->cancelBit;
    unlock();
    if (!isSavedLanguage(language)) {
        endForOtherLanguage();
        return 0;
    }
    setPhase(Phase::Downloading);

    error_t error = i18n::fetchLanguagePackDownload(locale, events, cancelBit);
    i18n::LanguagePackInfo info;
    i18n::LanguagePackDownload download;
    if (error == ERROR_NONE && i18n::getLanguagePackInfo(locale, info) && i18n::getLanguagePackDownload(locale, download)) {
        const auto fonts = lvgl::getFontConfiguration();
        const auto sizes = lvgl::getLanguageFontSizes(fonts.defaultSize, info.minFontSize, info.largeFont);
        const size_t cacheSize = info.hasFont() ? i18n::estimateLanguagePackFontCacheSize(info.glyphs, sizes, lvgl::getGeneratedFontBpp()) : 0;
        uint64_t needed = 0;
        uint64_t available = 0;
        if (!i18n::hasLanguagePackSpace(download.size, cacheSize, needed, available)) {
            lock();
            if (state != nullptr) {
                state->phase = Phase::Failed;
                char neededText[16];
                char freeText[16];
                snprintf(neededText, sizeof(neededText), "%.1f", static_cast<double>(needed) / (1024.0 * 1024.0));
                snprintf(freeText, sizeof(freeText), "%.1f", static_cast<double>(available) / (1024.0 * 1024.0));
                updateNotificationLocked(i18n::format(text(*state, "Not enough storage: {} MB is needed and {} MB is free."), { neededText, freeText }));
                state->workerRunning = false;
            }
            unlock();
            return 0;
        }
        error = i18n::installLanguagePack(locale, events, cancelBit, onProgress);
    } else if (error == ERROR_NONE) {
        error = ERROR_RESOURCE;
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to install the %s language pack", locale);
        lock();
        if (state != nullptr) {
            state->phase = Phase::Failed;
            updateNotificationLocked();
            state->workerRunning = false;
        }
        unlock();
        return 0;
    }

    if (!isSavedLanguage(language)) {
        endForOtherLanguage();
        return 0;
    }
    setPhase(Phase::PreparingFonts);
    auto fonts = lvgl::getFontConfiguration();
    lvgl::setLanguageFont(fonts, language);
    if (!lvgl::updateFontCache(fonts)) {
        LOG_E(TAG, "Failed to prepare the fonts of %s", locale);
    }

    lock();
    const bool hadUsablePack = state != nullptr && state->hadUsablePack;
    unlock();
    if (hadUsablePack && isSavedLanguage(language)) {
        // The catalogs of the outdated pack stay loaded until a restart
        setPhase(Phase::Done);
    } else if (hadUsablePack) {
        endForOtherLanguage();
        return 0;
    } else if (i18n::switchLanguage(language, true, true)) {
        // Saved again only when the user didn't pick another language meanwhile, which can't happen in between.
        // Done without a restart prompt, so a later connection doesn't start the job again.
        lock();
        if (state != nullptr) {
            dismissNotificationLocked();
            state->phase = Phase::Done;
        }
        unlock();
    } else if (!isSavedLanguage(language)) {
        endForOtherLanguage();
        return 0;
    } else {
        setPhase(Phase::Done);
    }
    lock();
    if (state != nullptr) {
        state->workerRunning = false;
    }
    unlock();
    return 0;
}

/** Starts the download, unless it runs or is done */
void requestDownload() {
    lock();
    if (state == nullptr || state->stopping || state->workerRunning || state->phase == Phase::Done) {
        unlock();
        return;
    }
    if (state->worker != nullptr) {
        thread_join(state->worker, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(state->worker);
        state->worker = nullptr;
    }
    // A cancel that a download signalled again would cancel this one
    task_event_group_wait(&state->events, state->cancelBit, false, nullptr, 0);
    state->worker = thread_alloc_full("language_pack", WORKER_STACK_SIZE, workerMain, nullptr, -1);
    if (state->worker == nullptr || thread_start(state->worker) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start the worker");
        if (state->worker != nullptr) {
            thread_free(state->worker);
            state->worker = nullptr;
        }
    } else {
        state->workerRunning = true;
    }
    unlock();
}

// endregion

// region Events

void openApp(const char* appId) {
    AppStartContext context;
    AppInstanceId instance = 0;
    if (!app_manager_is_running(appId) && app_start_context_from_id(appId, &context) == ERROR_NONE) {
        app_start_with_context(&context, &instance);
    }
}

void actionTask(void* /*parameter*/) {
    lock();
    const Phase phase = state != nullptr ? state->phase : Phase::Downloading;
    unlock();
    if (phase == Phase::Done) {
        app::shutdown::start(app::shutdown::MODE_REBOOT);
    } else if (phase == Phase::Waiting || (phase == Phase::Failed && !isNetworkConnected())) {
        openApp(WIFI_APP_ID);
    } else if (phase == Phase::Failed) {
        requestDownload();
    }
    vTaskDelete(nullptr);
}

/** Runs on the task of the UI, so it only starts a task that does the work */
void onNotificationAction(uint32_t /*id*/, void* /*data*/) {
    if (xTaskCreate(actionTask, "langpack_action", ACTION_STACK_SIZE / sizeof(StackType_t), nullptr, tskIDLE_PRIORITY + 2, nullptr) != pdPASS) {
        LOG_E(TAG, "Failed to start the task of the notification action");
    }
}

EventSubscription* networkConnectedSubscription = nullptr;

void onNetworkConnected(const void*, const void*, size_t, void*) {
    requestDownload();
}

/** A pack that Setup or the Language settings installed makes the notification obsolete */
void onPackInstalled(const char* locale) {
    lock();
    if (state != nullptr && !state->workerRunning && strcmp(locale, state->locale) == 0) {
        dismissNotificationLocked();
        state->phase = Phase::Done;
    }
    unlock();
}

// endregion

// region Service

/** The state is only allocated when the saved language needs a pack, in onStart() */
void* createService(const ::ServiceManifest* /*manifest*/) {
    return nullptr;
}

void destroyService(const ::ServiceManifest* /*manifest*/, void* /*data*/) {}

error_t onStart(::ServiceInstance* /*instance*/, void* /*data*/) {
    // A Setup that hasn't run yet asks for the pack itself. Safe mode doesn't download in the background.
    if (!app::setup::isCompleted() || safe_mode_is_active()) {
        return ERROR_NONE;
    }
    settings::SystemSettings settings;
    if (!settings::loadSystemSettings(settings)) {
        return ERROR_NONE;
    }
    const char* locale = i18n::getLanguagePackLocale(settings.language);
    // A language that this device can't show at all, e.g. one with a font on a device without external RAM, isn't offered
    if (locale == nullptr || !settings::isLanguageAvailable(settings.language, false) || i18n::isLanguagePackInstalled(locale) ||
        strlen(locale) >= sizeof(State::locale)) {
        return ERROR_NONE;
    }
    auto* created = tt::newObject<State>();
    if (created == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    created->language = settings.language;
    strcpy(created->locale, locale);
    created->hadUsablePack = i18n::isLanguagePackUsable(locale);
    task_event_group_construct(&created->events);
    if (task_event_group_claim_bit(&created->events, &created->cancelBit) != ERROR_NONE ||
        localisation_domain_open(nullptr, &created->domain) != ERROR_NONE) {
        task_event_group_destruct(&created->events);
        tt::deleteObject(created);
        return ERROR_OUT_OF_MEMORY;
    }
    // Does nothing until the state is set
    const error_t error = event_subscribe_callback(system_event_channel(KERNEL_EVENT_NETWORK_CONNECTED), nullptr, onNetworkConnected, nullptr, &networkConnectedSubscription);
    if (error != ERROR_NONE) {
        localisation_domain_close(created->domain);
        task_event_group_destruct(&created->events);
        tt::deleteObject(created);
        return error;
    }
    i18n::loadLanguageSetupCatalogs(locale);
    i18n::addLanguageSetupCatalogs(created->domain, SETUP_DOMAIN);
    LOG_I(TAG, "The %s language pack is %s", locale, created->hadUsablePack ? "outdated" : "missing");

    lock();
    state = created;
    updateNotificationLocked();
    unlock();
    i18n::setLanguagePackInstalledListener(onPackInstalled);
    if (isNetworkConnected()) {
        requestDownload();
    }
    return ERROR_NONE;
}

void onStop(::ServiceInstance* /*instance*/, void* /*data*/) {
    lock();
    State* current = state;
    unlock();
    if (current == nullptr) {
        return;
    }
    if (networkConnectedSubscription != nullptr) {
        event_unsubscribe(networkConnectedSubscription);
        networkConnectedSubscription = nullptr;
    }
    i18n::setLanguagePackInstalledListener(nullptr);
    // A notification action can still request a download, which must not start a worker that outlives the state
    lock();
    current->stopping = true;
    Thread* worker = current->worker;
    current->worker = nullptr;
    unlock();
    // A download stops, font generation finishes first
    task_event_group_signal(&current->events, current->cancelBit);
    if (worker != nullptr) {
        thread_join(worker, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(worker);
    }
    lock();
    dismissNotificationLocked();
    state = nullptr;
    unlock();
    localisation_domain_close(current->domain);
    task_event_group_destruct(&current->events);
    tt::deleteObject(current);
}

// endregion

}

extern const ::ServiceManifest manifest = {
    .id = SERVICE_ID,
    .create_service = createService,
    .destroy_service = destroyService,
    .on_start = onStart,
    .on_stop = onStop
};

}

#endif
