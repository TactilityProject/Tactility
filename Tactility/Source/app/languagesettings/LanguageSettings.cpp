#define L10N_APP "languagesettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/lvgl/FontCache.h>
#include <Tactility/lvgl/FontSizes.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/lvgl/Lvgl.h>
#include <Tactility/settings/Language.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/dialog.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/log.h>

#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/list.h>
#include <lvgl/widgets/toolbar.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace tt::app::languagesettings {

extern const ::AppManifest manifest;

namespace {

constexpr auto* TAG = "LanguageSettings";
/** Downloading and generating fonts need more stack than the app task has */
constexpr size_t WORKER_STACK_SIZE = 8192;

enum class Job {
    /** Checks the free storage, downloads and installs the pack, then generates its fonts */
    Install,
    /** Generates the fonts of the target language */
    PrepareFonts,
};

struct Context {
    uint32_t appInstanceId;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t selectBit = 0;
    uint32_t dialogBit = 0;
    uint32_t workerDoneBit = 0;
    uint32_t cancelBit = 0;
    /** The languages that the list shows */
    std::vector<settings::Language> languages;
    /** The language that is set, read by the app task so widgets don't read files */
    std::atomic<settings::Language> current = settings::Language::en_US;
    /** The index in languages that was picked */
    std::atomic<int32_t> requested = -1;
    /** The button that was pressed in the download dialog */
    std::atomic<int32_t> dialogResult = WINDOW_DIALOG_DISMISSED;
    /** Counts the picked languages, used by the app task only */
    uint32_t selection = 0;
    /** The selection that the download dialog asked about, so its answer doesn't apply to a language picked after it */
    uint32_t confirmedSelection = 0;

    // Used with the LVGL lock held
    lv_obj_t* list = nullptr;

    /** The dialog that shows the work of the worker, 0 without one */
    std::atomic<WindowProgressDialogId> progressDialog = 0;
    /** The cancelable dialog of the job that runs, 0 without one. Guarded by cancelMutex. */
    WindowProgressDialogId cancelableDialog = 0;
    /** Makes a cancel and the start of the next job happen one after the other */
    Mutex cancelMutex {};

    // The work of the worker: set before it starts, read after it's joined
    Thread* worker = nullptr;
    Job job = Job::Install;
    settings::Language target = settings::Language::en_US;
    lvgl::FontConfiguration targetFonts {};
    i18n::LanguagePackInfo packInfo;
    error_t workerResult = ERROR_NONE;
    bool fontFailure = false;
    /** Set when there wasn't enough storage for the pack */
    bool spaceFailure = false;
    uint64_t spaceNeeded = 0;
    uint64_t spaceFree = 0;
};

void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

void onLanguagePressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->requested = static_cast<int32_t>(lv_obj_get_index(lv_event_get_target_obj(event)));
    task_event_group_signal(ctx->eventGroup, ctx->selectBit);
}

/** Runs with the LVGL lock held */
void populateList(Context* ctx) {
    lv_obj_clean(ctx->list);
    const auto current = ctx->current.load();
    for (const auto language : ctx->languages) {
        auto* button = lvgl_list_add_button(ctx->list, language == current ? LV_SYMBOL_OK : nullptr, lvgl::getLanguageName(language));
        lv_obj_add_event_cb(button, onLanguagePressed, LV_EVENT_SHORT_CLICKED, ctx);
    }
    lvgl_list_hide_last_divider(ctx->list);
}

/** Runs on the task of the dialog, which can be after the job of the dialog ended and the next one started */
void onProgressCanceled(WindowProgressDialogId id, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    mutex_lock(&ctx->cancelMutex);
    if (id == ctx->cancelableDialog) {
        task_event_group_signal(ctx->eventGroup, ctx->cancelBit);
    }
    mutex_unlock(&ctx->cancelMutex);
}

/** Replaces the progress dialog, which has a cancel button when the work can be canceled */
void showProgress(Context* ctx, const char* title, bool cancelable) {
    window_manager_progress_dialog_close(ctx->progressDialog.exchange(0));
    WindowProgressDialogId id = 0;
    mutex_lock(&ctx->cancelMutex);
    if (window_manager_progress_dialog(ctx->appInstanceId, title, cancelable ? tr("Cancel") : nullptr, onProgressCanceled, ctx, &id) != ERROR_NONE) {
        LOG_E(TAG, "Failed to show the progress dialog");
    }
    ctx->progressDialog = id;
    ctx->cancelableDialog = cancelable ? id : 0;
    mutex_unlock(&ctx->cancelMutex);
}

void hideProgress(Context* ctx) {
    mutex_lock(&ctx->cancelMutex);
    ctx->cancelableDialog = 0;
    mutex_unlock(&ctx->cancelMutex);
    window_manager_progress_dialog_close(ctx->progressDialog.exchange(0));
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, tr("Language"));
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onBackPressed, ctx);

    // Scrolls the card when the languages don't fit
    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);

    auto* card = lvgl_card_create(wrapper);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 0, LV_STATE_DEFAULT);

    // The card provides the background
    ctx->list = lvgl_list_create(card);
    lv_obj_set_size(ctx->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ctx->list, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx->list, 0, LV_STATE_DEFAULT);
    populateList(ctx);
}

void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->list = nullptr;
}

void showError(Context* ctx, const char* message) {
    const char* buttons[] = { tr("OK") };
    window_manager_alert_dialog(ctx->appInstanceId, tr("Language pack"), message, buttons, 1, nullptr, nullptr);
}

std::string formatMegabytes(uint64_t bytes) {
    char text[16];
    snprintf(text, sizeof(text), "%.1f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

#ifdef TT_LANGUAGE_PACKS

int32_t workerMain(void* context) {
    auto* ctx = static_cast<Context*>(context);
    const char* locale = i18n::getLanguagePackLocale(ctx->target);
    ctx->fontFailure = false;
    ctx->spaceFailure = false;
    switch (ctx->job) {
        case Job::Install:
            // The size of the archive on the CDN is in its description, a pack on a storage card needs none
            if (!i18n::isLanguagePackOnStorage(locale)) {
                ctx->workerResult = i18n::fetchLanguagePackDownload(locale, ctx->eventGroup, ctx->cancelBit);
                if (ctx->workerResult != ERROR_NONE) {
                    break;
                }
                i18n::LanguagePackDownload download;
                i18n::getLanguagePackDownload(locale, download);
                const auto fonts = lvgl::getFontConfiguration();
                const auto sizes = lvgl::getLanguageFontSizes(fonts.defaultSize, ctx->packInfo.minFontSize, ctx->packInfo.largeFont);
                const size_t cacheSize = i18n::estimateLanguagePackFontCacheSize(ctx->packInfo.glyphs, sizes, lvgl::getGeneratedFontBpp());
                if (!i18n::hasLanguagePackSpace(download.size, cacheSize, ctx->spaceNeeded, ctx->spaceFree)) {
                    ctx->spaceFailure = true;
                    ctx->workerResult = ERROR_UNDEFINED;
                    break;
                }
            }
            ctx->workerResult = i18n::installLanguagePack(locale, ctx->eventGroup, ctx->cancelBit, [ctx](size_t done, size_t total) {
                window_manager_progress_dialog_set_progress(ctx->progressDialog, total > 0 ? static_cast<int32_t>(static_cast<uint64_t>(done) * 100 / total) : 0);
            });
            if (ctx->workerResult != ERROR_NONE) {
                break;
            }
            // Making the fonts has no progress and can't be canceled
            showProgress(ctx, tr("Preparing fonts..."), false);
            ctx->targetFonts = lvgl::getFontConfiguration();
            lvgl::setLanguageFont(ctx->targetFonts, ctx->target);
            [[fallthrough]];
        case Job::PrepareFonts:
            ctx->fontFailure = !lvgl::updateFontCache(ctx->targetFonts);
            ctx->workerResult = ctx->fontFailure ? ERROR_UNDEFINED : ERROR_NONE;
            break;
    }
    task_event_group_signal(ctx->eventGroup, ctx->workerDoneBit);
    return 0;
}

void startJob(Context* ctx, Job job, const char* status, bool cancelable) {
    ctx->job = job;
    ctx->worker = thread_alloc();
    if (ctx->worker == nullptr) {
        LOG_E(TAG, "Failed to create thread");
        showError(ctx, tr("The task could not be started. Try again."));
        return;
    }
    // A cancel of an earlier job is signalled again by the download, so it would cancel this one. A cancel of its dialog
    // that comes later is ignored, as the dialog of this job replaces it.
    mutex_lock(&ctx->cancelMutex);
    ctx->cancelableDialog = 0;
    task_event_group_wait(ctx->eventGroup, ctx->cancelBit, false, nullptr, 0);
    mutex_unlock(&ctx->cancelMutex);
    showProgress(ctx, status, cancelable);
    thread_set_name(ctx->worker, "language_pack");
    thread_set_stack_size(ctx->worker, WORKER_STACK_SIZE);
    thread_set_main_function(ctx->worker, workerMain, ctx);
    if (thread_start(ctx->worker) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start thread");
        thread_free(ctx->worker);
        ctx->worker = nullptr;
        hideProgress(ctx);
        showError(ctx, tr("The task could not be started. Try again."));
    }
}

void joinWorker(Context* ctx) {
    if (ctx->worker != nullptr) {
        thread_join(ctx->worker, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(ctx->worker);
        ctx->worker = nullptr;
    }
}

#endif

/** Sets the target language and restarts LVGL with its fonts, which rebuilds every window with the texts of the language */
void applyLanguage(Context* ctx) {
    bool loaded = true;
#ifdef TT_LANGUAGE_PACKS
    if (const char* locale = i18n::getLanguagePackLocale(ctx->target)) {
        loaded = i18n::loadLanguagePackCatalogs(locale);
    }
#endif
    // Saves the setting and reloads the catalogs, which read files. Without the catalog of the system it isn't saved.
    const bool saved = loaded && settings::setLanguage(ctx->target);
    if (saved) {
        ctx->current = ctx->target;
    }
    hideProgress(ctx);
    lvgl_lock();
    if (ctx->list != nullptr) {
        populateList(ctx);
    }
    lvgl_unlock();
    if (!saved) {
        // The language that was set stays
        showError(ctx, tr("The language could not be saved."));
        return;
    }
    LOG_I(TAG, "Restarting LVGL with the language");
    lvgl::stop();
    lvgl::loadFonts(ctx->targetFonts);
    lvgl::start();
}

void onDialogResult(int32_t buttonIndex, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->dialogResult = buttonIndex;
    task_event_group_signal(ctx->eventGroup, ctx->dialogBit);
}

#ifdef TT_LANGUAGE_PACKS
void confirmDownload(Context* ctx);
#endif

void onLanguageSelected(Context* ctx, settings::Language language) {
    ctx->selection++;
    if (language == ctx->current) {
        return;
    }
    ctx->target = language;
#ifdef TT_LANGUAGE_PACKS
    const char* locale = i18n::getLanguagePackLocale(language);
    if (locale != nullptr && !i18n::isLanguagePackInstalled(locale)) {
        if (!i18n::getLanguagePackInfo(locale, ctx->packInfo)) {
            showError(ctx, tr("The language pack could not be downloaded."));
        } else if (i18n::isLanguagePackOnStorage(locale)) {
            startJob(ctx, Job::Install, tr("Loading..."), false);
        } else {
            confirmDownload(ctx);
        }
        return;
    }
#endif
    ctx->targetFonts = lvgl::getFontConfiguration();
    lvgl::setLanguageFont(ctx->targetFonts, language);
    if (ctx->targetFonts == lvgl::getFontConfiguration()) {
        applyLanguage(ctx);
        return;
    }
#ifdef TT_LANGUAGE_PACKS
    startJob(ctx, Job::PrepareFonts, tr("Preparing fonts..."), false);
#endif
}

#ifdef TT_LANGUAGE_PACKS

/** Asks to download the pack of the target language. Its size is only known once the download starts. */
void confirmDownload(Context* ctx) {
    lvgl_lock();
    const std::string name = lvgl::getLanguageName(ctx->target);
    lvgl_unlock();
    const auto message = i18n::format(tr("{} needs a language pack. Download it?"), { name });
    const char* buttons[] = { tr("Download"), tr("Cancel") };
    ctx->confirmedSelection = ctx->selection;
    if (window_manager_alert_dialog(ctx->appInstanceId, tr("Language pack"), message.c_str(), buttons, 2, onDialogResult, ctx) != ERROR_NONE) {
        LOG_E(TAG, "Failed to show the download dialog");
    }
}

void onWorkerDone(Context* ctx) {
    joinWorker(ctx);
    const error_t result = ctx->workerResult;
    if (result == ERROR_NONE) {
        applyLanguage(ctx);
        return;
    }
    hideProgress(ctx);
    if (result == ERROR_INVALID_STATE) {
        return;
    }
    if (ctx->spaceFailure) {
        showError(ctx, i18n::format(tr("Not enough storage: {} MB is needed and {} MB is free."), { formatMegabytes(ctx->spaceNeeded), formatMegabytes(ctx->spaceFree) }).c_str());
    } else if (ctx->fontFailure) {
        showError(ctx, tr("The fonts of the language could not be prepared."));
    } else if (result == ERROR_NOT_SUPPORTED) {
        showError(ctx, tr("The downloaded language pack is damaged."));
    } else {
        showError(ctx, tr("The language pack could not be downloaded."));
    }
}

#endif

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx {};
    mutex_construct(&ctx.cancelMutex);
    ctx.appInstanceId = appInstanceId;
    ctx.current = settings::getLanguage();
    for (int32_t i = 0; i < static_cast<int32_t>(settings::Language::count); i++) {
        const auto language = static_cast<settings::Language>(i);
        if (settings::isLanguageAvailable(language, false)) {
            ctx.languages.push_back(language);
        }
    }
    std::ranges::sort(ctx.languages, settings::isListedBefore);

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.selectBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.dialogBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.workerDoneBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.cancelBit) == ERROR_NONE);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = window_manager_create_ext(appInstanceId, createWidgets, destroyWidgets, &ctx);

    bool shouldClose = false;
    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait(&event_group, ctx.selectBit | ctx.dialogBit | ctx.workerDoneBit | sub.bit, false, &flags, portMAX_DELAY);

        if (flags & ctx.selectBit) {
            const int32_t requested = ctx.requested.exchange(-1);
            if (ctx.worker == nullptr && requested >= 0 && requested < static_cast<int32_t>(ctx.languages.size())) {
                onLanguageSelected(&ctx, ctx.languages[requested]);
            }
        }

#ifdef TT_LANGUAGE_PACKS
        if (flags & ctx.workerDoneBit) {
            onWorkerDone(&ctx);
        }
        // Only for the language that the dialog asked about
        if ((flags & ctx.dialogBit) && ctx.dialogResult.exchange(WINDOW_DIALOG_DISMISSED) == 0 && ctx.worker == nullptr &&
            ctx.confirmedSelection == ctx.selection) {
            startJob(&ctx, Job::Install, tr("Downloading..."), true);
        }
#endif

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
        }
    }

#ifdef TT_LANGUAGE_PACKS
    // A download stops, font generation finishes first
    task_event_group_signal(&event_group, ctx.cancelBit);
    joinWorker(&ctx);
#endif
    window_manager_remove(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);
    // The cancel of a dialog has finished, as removing the window waits for it
    mutex_destruct(&ctx.cancelMutex);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.languagesettings",
    .name = "Language",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = 0,
    .stack = {}
};

} // namespace tt::app::languagesettings
