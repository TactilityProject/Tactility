#pragma once

#include <Tactility/app/timezone/TimeZoneView.h>
#include <Tactility/i18n/AppTranslations.h>
#include <Tactility/app/wifimanage/WifiManagePrivate.h>

#include <localisation/localisation.h>

#include <tactility/device.h>
#include <tactility/drivers/wifi.h>

#include <lvgl_window_manager/window_manager.h>

#include <lvgl/fonts.h>
#include <lvgl.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

namespace tt::app::setup {

/** Without language selection (CONFIG_TT_LANGUAGE_SELECTION) the setup starts at the welcome page */
#ifdef CONFIG_TT_LANGUAGE_SELECTION
constexpr bool LANGUAGE_SELECTION = true;
#else
constexpr bool LANGUAGE_SELECTION = false;
#endif

enum class Phase {
    /** Picks the language, before anything is shown in it */
    Language,
    Welcome,
    StepIntro,
    /** The choices of a step that has an intro page, see StepConfiguration::choiceTitle */
    StepChoice,
    /** The Wi-Fi network list, shown after the intro page of the Wi-Fi step */
    WifiSetup,
    Done
};

struct StepConfiguration {
    /** Identifies the step when the steps are made again, as the title is translated */
    const char* id = "";
    tt::std::string title {};
    tt::std::string description {};
    /** Optional: the text of the Continue button of the intro page, e.g. "Retry" after the step failed */
    tt::std::string continueLabel {};
    ::std::function<void()> run = nullptr;
    /** Optional: shows the page that the step ends on, when coming back from the next step. Called on the LVGL thread. */
    ::std::function<void()> showLast = nullptr;
    /** Optional: handles the result of the dialog that run() started */
    ::std::function<void(int32_t)> onResult = nullptr;
    /** What the page shows below its title */
    enum class Content {
        Description,
        /** The description, with the choices below it */
        Choice,
        /** The time zone list instead of the description */
        TimeZones,
        /** The Wi-Fi network list instead of the description, only used by Phase::WifiSetup */
        Wifi,
        /** The language list instead of the description, only used by Phase::Language */
        Languages
    } content = Content::Description;
    /** Optional: the title of a separate page with the choices, shown after the intro page that holds the description */
    tt::std::string choiceTitle {};
    /** The labels of the chips of a Content::Choice page */
    tt::std::vector<tt::std::string> choices {};
    /** The index in choices that is picked, -1 when none. Guarded by the LVGL lock. */
    int32_t choice = -1;
    /** Optional: the choice to pick when the page is shown and none was picked yet. Called with the LVGL lock held. */
    ::std::function<int32_t()> defaultChoice = nullptr;
};

struct Context {
    uint32_t appInstanceId;
    WindowId window = 0;

    Phase phase = Phase::Welcome;
    /** The setup completed before, and shows the steps that changed since */
    bool isUpdate = false;
    /** The ids of the steps that weren't completed in their latest version, see loadPendingSteps() */
    tt::std::vector<const char*> pendingSteps;
    size_t stepIndex = 0;
    tt::std::vector<StepConfiguration> steps;
    /** The page that picks the language: its choices are the language names and its choice the picked language */
    StepConfiguration languageStep;
    /** The settings::Language of each choice of languageStep, as the choices are sorted by name */
    tt::std::vector<int32_t> languageOrder;
    /** Rebuilds the texts of the steps, after the language changed. Runs on the app task. */
    ::std::function<void()> rebuildSteps = nullptr;
    /** Sets the language of a choice of languageStep and shows the current page in it. Called on the LVGL thread. */
    ::std::function<void(int32_t)> onLanguagePicked = nullptr;
    /** The number of the latest language pick, so a failure of an older one doesn't replace a newer choice. Guarded by the LVGL lock. */
    uint32_t languageRequest = 0;
    /** The settings::Language that is set. Guarded by the LVGL lock. */
    int32_t activeLanguage = 0;
    /**
     * The settings::Language that was picked, whose language pack isn't installed yet, or -1.
     * The language pack step after the Wi-Fi step downloads it and sets the language. Guarded by the LVGL lock.
     */
    int32_t pendingPackLanguage = -1;
    /** A language was picked with a key, so the page that shows it again moves the focus to Continue. Guarded by the LVGL lock. */
    bool focusContinue = false;
    /** What the language pack step shows instead of its question, e.g. its progress or an error. Guarded by the LVGL lock. */
    tt::std::string packStatus;
    /** Set while a language pack is installed or the language is set, which disables the buttons. Guarded by the LVGL lock. */
    bool busy = false;
    /** The progress of the language pack download in percent, or -1 when it isn't known. Guarded by the LVGL lock. */
    int32_t packProgress = -1;
    uint32_t pendingStepDialogId = 0;

    // Valid while the window is shown
    // The area above the buttons, which scrolls when the page doesn't fit
    lv_obj_t* content = nullptr;
    lv_obj_t* contentInner = nullptr;
    lv_obj_t* titleLabel = nullptr;
    lv_obj_t* descriptionLabel = nullptr;
    /** Below the description while the Setup is busy: a spinner, and a progress bar when the progress is known */
    lv_obj_t* progressView = nullptr;
    lv_obj_t* progressBar = nullptr;
    lv_obj_t* backButton = nullptr;
    lv_obj_t* skipButton = nullptr;
    lv_obj_t* continueButton = nullptr;
    lv_obj_t* stepIndicator = nullptr;
    lv_obj_t* bottom = nullptr;
    lv_obj_t* timeZoneContainer = nullptr;
    lv_obj_t* choiceChips = nullptr;
    lv_obj_t* wifiContainer = nullptr;

    // Guarded by the LVGL lock
    Device* wifiDevice = nullptr;
    EventSubscription* wifiSubscription = nullptr;
    wifimanage::State wifiState;
    /** The network that was picked last */
    tt::std::string wifiTarget;
    bool wifiConnectFailed = false;
    /** The SSIDs of the list items */
    tt::std::vector<tt::std::string> wifiSsids;
    // Wi-Fi work for the app's task, as it blocks. Guarded by the LVGL lock.
    TaskEventGroup* eventGroup = nullptr;
    /** Actions that block, which the app's task runs. Guarded by the LVGL lock. */
    uint32_t taskActionBit = 0;
    tt::std::vector<::std::function<void()>> taskActions;
    uint32_t wifiActionBit = 0;
    bool radioOnRequested = false;
    tt::std::string connectRequest;

    ::std::unique_ptr<timezone::TimeZoneView> timeZoneView;
    // The time zone picked on the time zone page, guarded by the LVGL lock
    ::std::string timeZoneName;
};

// Setup.cpp

/** @return true when this device has the step with @a id */
bool isStepAvailable(const char* id);
/** @return true when the step with @a id is available and wasn't completed in its latest version */
bool isStepShown(const Context* ctx, const char* id);

// SetupCompletion.cpp

/**
 * @param[out] pending the ids of the available steps that weren't completed in their latest version
 * @return false when the setup never completed
 */
bool loadPendingSteps(tt::std::vector<const char*>& pending);
/** Saves the latest version of each available step as completed */
void markCompleted();

// SetupLayout.cpp

uint32_t getStepCount(const Context* ctx);
enum LvglFontSize getTitleFontSize();
/** Shows the current page. Requires the LVGL lock. */
void renderCurrent(Context* ctx);
/** Fills the list container with the languages, and marks the picked one. Requires the LVGL lock. */
void renderLanguages(Context* ctx);

// SetupWifi.cpp

/** Claims the action bit and subscribes to Wi-Fi events, which are signalled on @a eventGroup */
void wifiStart(Context* ctx, TaskEventGroup* eventGroup);
void wifiStop(Context* ctx);
/** Handles the pending requests and events. Call it from the app's task. */
void wifiProcess(Context* ctx);
/** Shows the Wi-Fi page and turns Wi-Fi on */
void enterWifiSetup(Context* ctx);
/** Fills the Wi-Fi container for the current state. Requires the LVGL lock. */
void renderWifi(Context* ctx);

} // namespace

namespace tt::app::setup {
// The Setup app's domain is open while it runs, see AppTranslations.h
inline ::L10nDomain* getL10nDomain(const Context*) { return i18n::getAppDomain("setup"); }
inline ::L10nDomain* getL10nDomain(const Context&) { return i18n::getAppDomain("setup"); }
}

// Texts are translated with the domain of the Context that is named ctx
#define L10N_DOMAIN tt::app::setup::getL10nDomain(ctx)
#include <localisation/tr.h>
