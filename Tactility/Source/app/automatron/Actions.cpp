// SPDX-License-Identifier: GPL-3.0-or-later
#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_AUTOMATRON_ENABLED

#include <Tactility/app/automatron/Actions.h>

#include <Tactility/app/automatron/Input.h>
#include <Tactility/app/automatron/Selector.h>
#include <Tactility/app/automatron/Tree.h>

#include <app/manager.h>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>
#include <app/scheduler.h>
#include <app/signal.h>
#include <app/start.h>

#include <lvgl.h>
#include <lvgl/lvgl.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/Memory.hpp>
#include <tactility/delay.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/freertos/freertos.h>
#include <tactility/time.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace tt::app::automatron {

namespace {

/** How long a wait for the lock of LVGL takes to notice that the app was asked to end */
constexpr TickType_t LVGL_LOCK_INTERVAL = pdMS_TO_TICKS(100);
constexpr uint32_t POLL_INTERVAL_MS = 50;
constexpr uint32_t CLICK_HOLD_MS = 100;
constexpr uint32_t LONG_PRESS_HOLD_MS = 1000;
constexpr uint32_t AFTER_RELEASE_MS = 100;
constexpr uint32_t SWIPE_STEP_MS = 20;

constexpr uint32_t STOP_CHECK_INTERVAL_MS = 100;

/** The last instance that was asked to end */
::std::atomic<AppInstanceId> stoppedInstance { 0 };

void onSignal(int) {
    stoppedInstance = app_scheduler_current_app_id();
}

bool parseSelector(Session* session, const char* text, Selector& selector) {
    char error[96];
    if (!selectorParse(text, selector, error, sizeof(error))) {
        sessionFail(session, ERROR_INVALID_ARGUMENT, "invalid selector '%s': %s", text, error);
        return false;
    }
    return true;
}

/**
 * Locks LVGL. It stops for a moment when e.g. a theme is applied, so this waits for it to return.
 * The timeout counts from start. LVGL isn't locked when this fails.
 */
error_t lockUi(Session* session, size_t start, uint32_t timeout) {
    while (!lvgl_try_lock(LVGL_LOCK_INTERVAL)) {
        if (get_millis() - start >= timeout) {
            return sessionFail(session, ERROR_INVALID_STATE, "the UI isn't running or is busy");
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
    return ERROR_NONE;
}

/** The timeout counts from start */
error_t countMatches(Session* session, const Selector& selector, size_t start, uint32_t timeout, size_t* outCount) {
    if (const error_t uiError = lockUi(session, start, timeout); uiError != ERROR_NONE) {
        return uiError;
    }
    ObjectList matches;
    selectorMatch(selector, matches);
    lvgl_unlock();
    *outCount = matches.size();
    return ERROR_NONE;
}

/** Waits until something matches, so actions work right after the UI changed. The timeout of the session counts from start. */
error_t waitPresent(Session* session, const char* text, const Selector& selector, size_t start) {
    while (true) {
        size_t count = 0;
        if (const error_t error = countMatches(session, selector, start, session->timeoutMs, &count); error != ERROR_NONE) {
            return error;
        }
        if (count > 0) {
            return ERROR_NONE;
        }
        if (get_millis() - start >= session->timeoutMs) {
            return sessionFail(session, ERROR_NOT_FOUND, "nothing matches '%s'", text);
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
}

/** The center of the shown part of the first match, or of its nearest clickable ancestor */
error_t findClickPoint(Session* session, const char* text, int32_t* x, int32_t* y) {
    Selector selector;
    if (!parseSelector(session, text, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    const size_t start = get_millis();
    error_t error = waitPresent(session, text, selector, start);
    if (error != ERROR_NONE) {
        return error;
    }

    ObjectList matches;
    lv_area_t area;
    bool shown = false;
    if (const error_t uiError = lockUi(session, start, session->timeoutMs); uiError != ERROR_NONE) {
        return uiError;
    }
    selectorMatch(selector, matches);
    if (!matches.empty()) {
        lv_obj_t* target = matches[0];
        while (target != nullptr && !lv_obj_is_clickable(target)) {
            target = lv_obj_get_parent(target);
        }
        if (target == nullptr) {
            target = matches[0];
        }
        lv_obj_scroll_to_view_recursive(target, LV_ANIM_OFF);
        lv_obj_update_layout(target);
        shown = treeVisibleArea(target, &area);
    }
    lvgl_unlock();

    if (matches.empty()) {
        return sessionFail(session, ERROR_NOT_FOUND, "nothing matches '%s'", text);
    }
    if (!shown) {
        return sessionFail(session, ERROR_INVALID_STATE, "'%s' is not shown", text);
    }
    *x = (area.x1 + area.x2) / 2;
    *y = (area.y1 + area.y2) / 2;
    return ERROR_NONE;
}

error_t ensureInput(Session* session, bool touch) {
    if (touch && session->input == nullptr) {
        session->input = inputAlloc();
        if (session->input == nullptr) {
            return sessionFail(session, ERROR_OUT_OF_MEMORY, "out of memory");
        }
    }
    const error_t error = touch ? inputEnsureTouch(session->input) : inputEnsureKeyboard(inputKeyboard());
    if (error != ERROR_NONE) {
        return sessionFail(session, error, "could not create the virtual %s: %s", touch ? "touchscreen" : "keyboard", error_to_string(error));
    }
    return ERROR_NONE;
}

// LVGL rotates the points of touch devices with the display, so they are reported for the unrotated display
error_t touchSet(Session* session, bool pressed, int32_t x, int32_t y) {
    if (const error_t uiError = lockUi(session, get_millis(), session->timeoutMs); uiError != ERROR_NONE) {
        return uiError;
    }
    const lv_display_rotation_t rotation = lv_display_get_rotation(nullptr);
    const int32_t right = lv_display_get_horizontal_resolution(nullptr) - 1;
    const int32_t bottom = lv_display_get_vertical_resolution(nullptr) - 1;
    lvgl_unlock();
    Input* input = session->input;
    switch (rotation) {
        case LV_DISPLAY_ROTATION_90: inputTouchSet(input, pressed, y, right - x); break;
        case LV_DISPLAY_ROTATION_180: inputTouchSet(input, pressed, right - x, bottom - y); break;
        case LV_DISPLAY_ROTATION_270: inputTouchSet(input, pressed, bottom - y, x); break;
        default: inputTouchSet(input, pressed, x, y); break;
    }
    return ERROR_NONE;
}

error_t press(Session* session, int32_t x, int32_t y, uint32_t holdMs) {
    error_t error = ensureInput(session, true);
    if (error == ERROR_NONE) {
        error = touchSet(session, true, x, y);
    }
    if (error == ERROR_NONE) {
        error = sessionDelay(session, holdMs);
    }
    if (error == ERROR_NONE) {
        error = touchSet(session, false, x, y);
    }
    return error != ERROR_NONE ? error : sessionDelay(session, AFTER_RELEASE_MS);
}

error_t queueKey(Session* session, uint32_t codepoint) {
    for (bool pressed : { true, false }) {
        const size_t start = get_millis();
        while (!inputKeyQueue(inputKeyboard(), codepoint, pressed)) {
            if (get_millis() - start >= session->timeoutMs) {
                inputKeysClear(inputKeyboard());
                return sessionFail(session, ERROR_TIMEOUT, "keys are not read");
            }
            if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
                inputKeysClear(inputKeyboard());
                return stopError;
            }
        }
    }
    return ERROR_NONE;
}

error_t waitKeysRead(Session* session) {
    const size_t start = get_millis();
    while (inputKeysPending(inputKeyboard())) {
        if (get_millis() - start >= session->timeoutMs) {
            inputKeysClear(inputKeyboard());
            return sessionFail(session, ERROR_TIMEOUT, "keys are not read");
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS / 2); stopError != ERROR_NONE) {
            inputKeysClear(inputKeyboard());
            return stopError;
        }
    }
    return sessionDelay(session, AFTER_RELEASE_MS);
}

/** Decodes one UTF-8 character. @return the codepoint, or 0 at the end */
uint32_t nextCodepoint(const char*& text) {
    const auto first = static_cast<uint8_t>(*text);
    if (first == 0) {
        return 0;
    }
    text++;
    int extra = 0;
    uint32_t codepoint = first;
    if ((first & 0xE0) == 0xC0) {
        extra = 1;
        codepoint = first & 0x1F;
    } else if ((first & 0xF0) == 0xE0) {
        extra = 2;
        codepoint = first & 0x0F;
    } else if ((first & 0xF8) == 0xF0) {
        extra = 3;
        codepoint = first & 0x07;
    }
    for (int i = 0; i < extra && (static_cast<uint8_t>(*text) & 0xC0) == 0x80; i++) {
        codepoint = (codepoint << 6) | (static_cast<uint8_t>(*text) & 0x3F);
        text++;
    }
    return codepoint;
}

void appendLine(const char* line, void* context) {
    static_cast<std::string*>(context)->append(line);
}

}

error_t sessionFail(Session* session, error_t error, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(session->lastError, sizeof(session->lastError), format, arguments);
    va_end(arguments);
    return error;
}

void sessionHandleSignals() {
    for (int sig : { SIGINT, SIGTERM, SIGHUP }) {
        signal(sig, onSignal);
    }
}

bool sessionIsStopped() {
    app_signal_deliver_pending();
    return stoppedInstance == app_scheduler_current_app_id();
}

error_t sessionCheckStopped(Session* session) {
    return sessionIsStopped() ? sessionFail(session, ERROR_CANCELLED, "stopped") : ERROR_NONE;
}

error_t sessionDelay(Session* session, uint32_t milliseconds) {
    const size_t start = get_millis();
    while (true) {
        if (const error_t error = sessionCheckStopped(session); error != ERROR_NONE) {
            return error;
        }
        const size_t elapsed = get_millis() - start;
        if (elapsed >= milliseconds) {
            return ERROR_NONE;
        }
        delay_millis(static_cast<uint32_t>(::std::min<size_t>(milliseconds - elapsed, STOP_CHECK_INTERVAL_MS)));
    }
}

error_t actionAppStart(Session* session, const char* appId, int argc, const char* const argv[]) {
    AppStartContext context;
    error_t error = app_start_context_from_id(appId, &context);
    if (error != ERROR_NONE) {
        return sessionFail(session, error, "app '%s' is not installed", appId);
    }
    if (argc > 0) {
        app_start_context_set_arguments_ext(&context, argc, argv);
    }
    AppInstanceId instance = 0;
    error = app_start_with_context(&context, &instance);
    if (error != ERROR_NONE) {
        return sessionFail(session, error, "could not start '%s': %s", appId, error_to_string(error));
    }
    return ERROR_NONE;
}

error_t actionAppStop(Session* session, const char* appId) {
    AppInstanceId instance = 0;
    if (app_manager_find_running_instance(appId, &instance) != ERROR_NONE) {
        return sessionFail(session, ERROR_NOT_FOUND, "app '%s' is not running", appId);
    }
    if (instance == app_scheduler_current_app_id()) {
        return sessionFail(session, ERROR_NOT_ALLOWED, "an app can't stop itself");
    }
    const error_t error = app_manager_stop(instance);
    if (error != ERROR_NONE) {
        return sessionFail(session, error, "could not stop '%s': %s", appId, error_to_string(error));
    }
    return ERROR_NONE;
}

namespace {

struct RunningApp {
    AppInstanceId instance;
    AppId id;
};

/** @return the running instances of apps with a window, the most recent instance of each app */
std::vector<RunningApp> findRunningWindowApps() {
    std::vector<RunningApp> manifests;
    app_manager_for_each_manifest([](const AppManifest* manifest, void* context) {
        if ((manifest->flags & APP_MANIFEST_FLAG_HEADLESS) == 0) {
            auto* list = static_cast<std::vector<RunningApp>*>(context);
            list->emplace_back();
            snprintf(list->back().id, sizeof(AppId), "%s", manifest->id);
        }
    }, &manifests);

    std::vector<RunningApp> running;
    for (auto& app : manifests) {
        if (app_manager_find_running_instance(app.id, &app.instance) == ERROR_NONE) {
            running.push_back(app);
        }
    }
    return running;
}

}

bool actionIsAppShown(Session*, const char* appId) {
    AppInstanceId instance = 0;
    if (app_manager_find_running_instance(appId, &instance) != ERROR_NONE ||
        app_manager_get_state(instance) != APP_INSTANCE_STATE_ACTIVE) {
        return false;
    }
    if (!lvgl_is_running()) {
        // A fullscreen app draws on the display itself, without a window: it's the last one that started
        AppInstanceId last = 0;
        for (const auto& app : findRunningWindowApps()) {
            last = ::std::max(last, app.instance);
        }
        return last == instance;
    }
    AppInstanceId topmost = 0;
    return window_manager_get_topmost_app(&topmost) == ERROR_NONE && topmost == instance;
}

error_t actionWaitApp(Session* session, const char* appId, uint32_t timeoutMs) {
    const uint32_t timeout = sessionTimeout(session, timeoutMs);
    const size_t start = get_millis();
    while (!actionIsAppShown(session, appId)) {
        if (get_millis() - start >= timeout) {
            return sessionFail(session, ERROR_TIMEOUT, "app '%s' is not shown after %u ms", appId, static_cast<unsigned>(timeout));
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
    return ERROR_NONE;
}

bool actionIsAppRunning(const char* appId) {
    AppInstanceId instance = 0;
    return app_manager_find_running_instance(appId, &instance) == ERROR_NONE;
}

bool actionIsAppInstalled(const char* appId) {
    AppManifest manifest;
    return app_manager_find_manifest(appId, &manifest) == ERROR_NONE;
}

void actionPrintBuiltInApps() {
    std::vector<std::string> ids;
    app_manager_for_each_manifest([](const AppManifest* manifest, void* context) {
        if (manifest->location.type == APP_LOCATION_MEMORY && (manifest->flags & (APP_MANIFEST_FLAG_HEADLESS | APP_MANIFEST_FLAG_HIDDEN)) == 0) {
            static_cast<std::vector<std::string>*>(context)->emplace_back(manifest->id);
        }
    }, &ids);
    for (const auto& id : ids) {
        printf("%s\n", id.c_str());
    }
}

error_t actionWaitAppRunning(Session* session, const char* appId, bool running, uint32_t timeoutMs) {
    const uint32_t timeout = sessionTimeout(session, timeoutMs);
    const size_t start = get_millis();
    while (actionIsAppRunning(appId) != running) {
        if (get_millis() - start >= timeout) {
            return sessionFail(session, ERROR_TIMEOUT, "app '%s' is %s after %u ms", appId, running ? "not running" : "still running",
                static_cast<unsigned>(timeout));
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
    return ERROR_NONE;
}

error_t actionCloseApps(Session* session) {
    // The launcher was started first, so it has the lowest instance id
    AppInstanceId launcher = 0;
    bool haveLauncher = false;
    const size_t start = get_millis();
    while (true) {
        const auto running = findRunningWindowApps();
        if (!haveLauncher) {
            for (const auto& app : running) {
                if (!haveLauncher || app.instance < launcher) {
                    launcher = app.instance;
                    haveLauncher = true;
                }
            }
        }
        const RunningApp* remaining = nullptr;
        for (const auto& app : running) {
            if (app.instance != launcher) {
                remaining = &app;
                // Stopping twice is harmless while an app winds down
                app_manager_stop(app.instance);
            }
        }
        if (remaining == nullptr) {
            return ERROR_NONE;
        }
        if (get_millis() - start >= session->timeoutMs) {
            return sessionFail(session, ERROR_TIMEOUT, "app '%s' didn't stop after %u ms", remaining->id,
                static_cast<unsigned>(session->timeoutMs));
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
}

error_t actionFind(Session* session, const char* selectorText, ObjectInfo* outInfo) {
    Selector selector;
    if (!parseSelector(session, selectorText, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    ObjectList matches;
    if (const error_t uiError = lockUi(session, get_millis(), session->timeoutMs); uiError != ERROR_NONE) {
        return uiError;
    }
    selectorMatch(selector, matches);
    if (!matches.empty()) {
        treeFillInfo(matches[0], outInfo);
    }
    lvgl_unlock();
    if (matches.empty()) {
        return sessionFail(session, ERROR_NOT_FOUND, "nothing matches '%s'", selectorText);
    }
    return ERROR_NONE;
}

error_t actionFindText(Session* session, const char* selectorText, const char* expected, ObjectInfo* outInfo, bool* outEqual) {
    Selector selector;
    if (!parseSelector(session, selectorText, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    ObjectList matches;
    std::string buffer;
    if (const error_t uiError = lockUi(session, get_millis(), session->timeoutMs); uiError != ERROR_NONE) {
        return uiError;
    }
    selectorMatch(selector, matches);
    if (!matches.empty()) {
        treeFillInfo(matches[0], outInfo);
        const char* text = treeText(matches[0], buffer);
        *outEqual = strcmp(text != nullptr ? text : "", expected) == 0;
    }
    lvgl_unlock();
    if (matches.empty()) {
        return sessionFail(session, ERROR_NOT_FOUND, "nothing matches '%s'", selectorText);
    }
    return ERROR_NONE;
}

error_t actionCount(Session* session, const char* selectorText, size_t* outCount) {
    Selector selector;
    if (!parseSelector(session, selectorText, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    return countMatches(session, selector, get_millis(), session->timeoutMs, outCount);
}

error_t actionWaitFor(Session* session, const char* selectorText, bool present, uint32_t timeoutMs) {
    Selector selector;
    if (!parseSelector(session, selectorText, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    const uint32_t timeout = sessionTimeout(session, timeoutMs);
    const size_t start = get_millis();
    while (true) {
        size_t count = 0;
        if (const error_t error = countMatches(session, selector, start, timeout, &count); error != ERROR_NONE) {
            return error;
        }
        if ((count > 0) == present) {
            return ERROR_NONE;
        }
        if (get_millis() - start >= timeout) {
            return sessionFail(session, ERROR_TIMEOUT, "'%s' is %s after %u ms", selectorText, present ? "not shown" : "still shown", static_cast<unsigned>(timeout));
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
}

error_t actionWaitSettled(Session* session, uint32_t quietMs, uint32_t timeoutMs) {
    const uint32_t timeout = sessionTimeout(session, timeoutMs);
    const size_t start = get_millis();
    uint32_t previous = 0;
    size_t stableSince = start;
    bool first = true;
    while (true) {
        if (const error_t uiError = lockUi(session, start, timeout); uiError != ERROR_NONE) {
            return uiError;
        }
        uint32_t signature = treeSignature();
        lvgl_unlock();
        AppInstanceId topmost = 0;
        window_manager_get_topmost_app(&topmost);
        signature ^= topmost * 2654435761u;

        const size_t now = get_millis();
        if (first || signature != previous) {
            previous = signature;
            stableSince = now;
            first = false;
        } else if (now - stableSince >= quietMs) {
            return ERROR_NONE;
        }
        if (now - start >= timeout) {
            return sessionFail(session, ERROR_TIMEOUT, "the UI didn't settle within %u ms", static_cast<unsigned>(timeout));
        }
        if (const error_t stopError = sessionDelay(session, POLL_INTERVAL_MS); stopError != ERROR_NONE) {
            return stopError;
        }
    }
}

error_t actionClick(Session* session, const char* selector) {
    int32_t x = 0;
    int32_t y = 0;
    const error_t error = findClickPoint(session, selector, &x, &y);
    return error != ERROR_NONE ? error : press(session, x, y, CLICK_HOLD_MS);
}

error_t actionLongPress(Session* session, const char* selector) {
    int32_t x = 0;
    int32_t y = 0;
    const error_t error = findClickPoint(session, selector, &x, &y);
    return error != ERROR_NONE ? error : press(session, x, y, LONG_PRESS_HOLD_MS);
}

error_t actionTap(Session* session, int32_t x, int32_t y) {
    return press(session, x, y, CLICK_HOLD_MS);
}

error_t actionSwipe(Session* session, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t durationMs) {
    error_t error = ensureInput(session, true);
    if (error != ERROR_NONE) {
        return error;
    }
    const uint32_t steps = durationMs / SWIPE_STEP_MS > 0 ? durationMs / SWIPE_STEP_MS : 1;
    for (uint32_t step = 0; step <= steps; step++) {
        const int32_t x = x1 + (x2 - x1) * static_cast<int32_t>(step) / static_cast<int32_t>(steps);
        const int32_t y = y1 + (y2 - y1) * static_cast<int32_t>(step) / static_cast<int32_t>(steps);
        error = touchSet(session, true, x, y);
        if (error == ERROR_NONE) {
            error = sessionDelay(session, SWIPE_STEP_MS);
        }
        if (error != ERROR_NONE) {
            return error;
        }
    }
    error = touchSet(session, false, x2, y2);
    return error != ERROR_NONE ? error : sessionDelay(session, AFTER_RELEASE_MS);
}

error_t actionTypeText(Session* session, const char* text) {
    error_t error = ensureInput(session, false);
    if (error != ERROR_NONE) {
        return error;
    }
    const char* cursor = text;
    for (uint32_t codepoint = nextCodepoint(cursor); codepoint != 0; codepoint = nextCodepoint(cursor)) {
        error = queueKey(session, codepoint == '\n' ? static_cast<uint32_t>(CODEPOINT_ENTER) : codepoint);
        if (error != ERROR_NONE) {
            return error;
        }
    }
    return waitKeysRead(session);
}

error_t actionKey(Session* session, uint32_t codepoint) {
    error_t error = ensureInput(session, false);
    if (error == ERROR_NONE) {
        error = queueKey(session, codepoint);
    }
    return error != ERROR_NONE ? error : waitKeysRead(session);
}

error_t actionSetText(Session* session, const char* selectorText, const char* text) {
    Selector selector;
    if (!parseSelector(session, selectorText, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    const size_t start = get_millis();
    error_t error = waitPresent(session, selectorText, selector, start);
    if (error != ERROR_NONE) {
        return error;
    }
    ObjectList matches;
    bool isTextarea = false;
    if (const error_t uiError = lockUi(session, start, session->timeoutMs); uiError != ERROR_NONE) {
        return uiError;
    }
    selectorMatch(selector, matches);
    if (!matches.empty()) {
        isTextarea = treeIsType(matches[0], "textarea");
        if (isTextarea) {
            lv_textarea_set_text(matches[0], text);
        }
    }
    lvgl_unlock();
    if (matches.empty()) {
        return sessionFail(session, ERROR_NOT_FOUND, "nothing matches '%s'", selectorText);
    }
    if (!isTextarea) {
        return sessionFail(session, ERROR_INVALID_ARGUMENT, "'%s' is not a textarea", selectorText);
    }
    return ERROR_NONE;
}

error_t actionDump(Session* session, const char* selectorText) {
    Selector selector;
    if (selectorText != nullptr && !parseSelector(session, selectorText, selector)) {
        return ERROR_INVALID_ARGUMENT;
    }
    // Output is written after unlocking, so a slow reader doesn't block LVGL
    auto* text = newObject<std::string>();
    if (text == nullptr) {
        return sessionFail(session, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    ObjectList roots;
    if (const error_t uiError = lockUi(session, get_millis(), session->timeoutMs); uiError != ERROR_NONE) {
        deleteObject(text);
        return uiError;
    }
    if (selectorText != nullptr) {
        selectorMatch(selector, roots);
    } else {
        treeGetRoots(roots);
    }
    for (lv_obj_t* root : roots) {
        treeDump(root, appendLine, text);
    }
    lvgl_unlock();

    fputs(text->c_str(), stdout);
    fflush(stdout);
    deleteObject(text);
    if (roots.empty()) {
        return sessionFail(session, ERROR_NOT_FOUND, "nothing matches '%s'", selectorText != nullptr ? selectorText : "");
    }
    return ERROR_NONE;
}

void actionCheck(Session* session, bool ok, const char* description) {
    if (ok) {
        session->passed++;
    } else {
        session->failed++;
        printf("FAIL %s\n", description);
        fflush(stdout);
    }
}

} // namespace tt::app::automatron

#endif
