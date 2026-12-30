#include <Tactility/app/terminal/KeyboardInput.h>
#include <Tactility/app/terminal/Scrollback.h>
#include <Tactility/app/terminal/Shell.h>
#include <Tactility/app/terminal/Terminal.h>
#include <Tactility/app/terminal/TerminalRenderer.h>
#include <Tactility/app/terminal/TouchInput.h>
#include <Tactility/lvgl/Fonts.h>

#include <binfont/binfont.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/file_ops.h>

#include <tactility/log.h>

#include <tactility/freertos/freertos.h>
#include <tactility/freertos/task.h>

#include <Tactility/settings/TerminalSettings.h>

#include <atomic>
#include <cstring>
#include <memory>

#ifdef ESP_PLATFORM
#include <esp_log.h>
#endif

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

constexpr auto* TAG = "terminal";

// Keyboard polling and redraw cadence. Shell output wakes the I/O task early, so this mostly bounds
// how long a keypress waits to be picked up.
constexpr uint32_t RENDER_INTERVAL_MS = 16;

// The I/O task polls the keyboards, paints the screen, and watches for the touch-to-exit gesture.
// It runs a step above this app's own task: input, drawing and the exit gesture must keep working
// while that task is blocked draining a shell that is itself blocked running something, which is
// the entire reason this is a separate task.
// Its stack is in external RAM, so it must not access files.
constexpr uint32_t IO_TASK_STACK = 8 * 1024;
constexpr ThreadPriority IO_TASK_PRIORITY = THREAD_PRIORITY_HIGHER;

// How far one Ctrl+Up/Down moves the scrollback view
constexpr int SCROLL_STEP_LINES = 5;

// Palette entries of the default text and background colours, see VTERM_DEFAULT_ATTR
constexpr int PALETTE_FOREGROUND = VTERM_WHITE;
constexpr int PALETTE_BACKGROUND = VTERM_BLACK;

namespace {

/** Rounds towards negative infinity, so the remainder of a scroll distance is never negative */
int floorDivide(int value, int divisor) {
    const int quotient = value / divisor;
    return (value % divisor != 0 && (value < 0) != (divisor < 0)) ? quotient - 1 : quotient;
}

/** The state of one terminal. Lives in runTerminal()'s frame, which outlives the I/O task: runTerminal() waits for it to end. */
struct TerminalState {
    vterm_session_t* session;
    Scrollback scrollback;

    /** Set once the shell should wind down (touch-to-exit in ioTask(), or APP_EVENT_CLOSE in runShell()). Read by runShell()'s own
     * pump loop, which closes the shell app's stdin to unstick it (see that loop's own comment). */
    volatile bool stopRequested = false;

    /** Set once runShell() has returned. The I/O task keeps running until then, because runShell()
     * notifies it about output until the very end. */
    std::atomic<bool> shellFinished = false;

    /** The size of the grid after it changed, for runShell() */
    std::atomic<uint32_t> newSize = 0;

    /** Set by handleKey(), so the I/O task knows that keys were handled */
    bool keyHandled = false;

    /** Called by the I/O task when Ctrl+, is pressed, or nullptr when there are no settings */
    void (*settingsRequested)() = nullptr;

    /** The palette of vterm before the settings changed it */
    uint16_t originalPalette[16];

    KeyboardInput keyboards;
    TouchInput touch;
    bool touchToExit;
    TerminalRenderer& renderer;
    QueueHandle_t keys;
    uint32_t settingsRevision = 0;
    // Scrolled pixels that don't make a whole line, shown by moving the grid down by part of a row
    int scrollPixelOffset = 0;

    TerminalState(vterm_session_t* session, TerminalRenderer& renderer, bool touchToExit, QueueHandle_t keys) :
        session(session), scrollback(session), touchToExit(touchToExit), renderer(renderer), keys(keys) {
        memcpy(originalPalette, vterm_get_palette(session), sizeof(originalPalette));
    }
};

void captureTopLine(void* context) {
    static_cast<Scrollback*>(context)->captureTopLine();
}

void applySettings(TerminalState& state, const tt::settings::terminal::TerminalSettings& settings) {
    uint16_t palette[16];
    memcpy(palette, state.originalPalette, sizeof(palette));
    palette[PALETTE_FOREGROUND] = settings.foreground;
    palette[PALETTE_BACKGROUND] = settings.background;
    vterm_set_palette(state.session, palette);
    state.renderer.setCursorStyle(settings.cursorStyle);
    state.renderer.setCursorBlink(settings.cursorBlink);
}

/**
 * Translates a kernel keyboard event into the byte a terminal expects.
 * Returns 0 for keys with no terminal representation.
 */
char translateKey(const KeyboardKeyData& data) {
    // Ctrl chords first, so they win over the plain-letter reading of the same key code.
    if ((data.modifiers & KEYBOARD_MODIFIER_CTRL) && data.key >= 'a' && data.key <= 'z') {
        return static_cast<char>(data.key & 0x1F);
    }
    if ((data.modifiers & KEYBOARD_MODIFIER_CTRL) && data.key >= 'A' && data.key <= 'Z') {
        return static_cast<char>(data.key & 0x1F);
    }

    switch (data.key) {
        case CODEPOINT_ENTER: return '\r';
        case CODEPOINT_BACKSPACE: return 0x7F; // DEL, which is what linenoise expects for backspace
        case CODEPOINT_ESCAPE: return 0x1B;
        default: break;
    }

    if (data.key == CODEPOINT_TAB && !(data.modifiers & KEYBOARD_MODIFIER_CTRL)) {
        return '\t';
    }

    if (data.key >= 0x20 && data.key < 0x7F) {
        return static_cast<char>(data.key);
    }

    return 0;
}

/**
 * Feeds keys without a character to the terminal as the escape sequences of xterm.
 * @return false if the key has no such sequence
 */
bool feedKeySequence(vterm_session_t* session, uint32_t key) {
    const char* sequence = nullptr;
    char cursorKey = 0;
    switch (key) {
        case CODEPOINT_ARROW_UP: cursorKey = 'A'; break;
        case CODEPOINT_ARROW_DOWN: cursorKey = 'B'; break;
        case CODEPOINT_ARROW_RIGHT: cursorKey = 'C'; break;
        case CODEPOINT_ARROW_LEFT: cursorKey = 'D'; break;
        case CODEPOINT_HOME: cursorKey = 'H'; break;
        case CODEPOINT_END: cursorKey = 'F'; break;
        case CODEPOINT_DELETE: sequence = "\x1B[3~"; break;
        default: return false;
    }
    const int vt = vterm_get_active(session);
    if (cursorKey != 0) {
        vterm_send_input(session, vt, '\x1B');
        vterm_send_input(session, vt, vterm_get_application_cursor_keys(session, vt) ? 'O' : '[');
        vterm_send_input(session, vt, cursorKey);
        return true;
    }
    for (const char* c = sequence; *c != '\0'; c++) {
        vterm_send_input(session, vt, *c);
    }
    return true;
}

/**
 * Handles one key from a keyboard.
 * @return true if the scrollback view moved
 */
bool handleKey(unsigned int key, bool ctrl, bool alt, void* context) {
    auto& state = *static_cast<TerminalState*>(context);
    state.keyHandled = true;

    if (ctrl && key == ',' && state.settingsRequested != nullptr) {
        state.settingsRequested();
        return false;
    }

    if (ctrl) {
        if (key == CODEPOINT_ARROW_UP) {
            return state.scrollback.scroll(SCROLL_STEP_LINES);
        }
        if (key == CODEPOINT_ARROW_DOWN) {
            return state.scrollback.scroll(-SCROLL_STEP_LINES);
        }
    }

    // Any other key returns to the live screen: someone typing wants to see the prompt they are
    // typing at rather than whatever history was being reviewed.
    const bool viewChanged = state.scrollback.reset();

    // Keys without a character become escape sequences, everything else maps to a single byte
    if (!ctrl && feedKeySequence(state.session, key)) {
        return viewChanged;
    }

    KeyboardKeyData data {};
    data.key = key;
    data.pressed = true;
    data.modifiers = (ctrl ? KEYBOARD_MODIFIER_CTRL : 0) | (alt ? KEYBOARD_MODIFIER_ALT : 0);

    const char c = translateKey(data);
    if (c != 0) {
        // Alt sends ESC before the character
        if (alt) {
            vterm_send_input(state.session, vterm_get_active(state.session), '\x1B');
        }
        vterm_send_input(state.session, vterm_get_active(state.session), c);
    }
    return viewChanged;
}

/**
 * Scrolls by the pixels that touch input asked for: whole lines through the scrollback, and the rest by moving the grid.
 * @return true if the scrollback view moved
 */
bool scrollByPixels(TerminalState& state, int pixels) {
    Scrollback& scrollback = state.scrollback;
    const int cellHeight = state.renderer.cellHeightPixels();
    if (cellHeight <= 0) {
        return false;
    }
    const int total = state.scrollPixelOffset + pixels;
    const int lines = floorDivide(total, cellHeight);
    const int before = scrollback.offset();
    if (lines != 0) {
        scrollback.scroll(lines);
    }
    const int moved = scrollback.offset() - before;
    // At either end of the history, the view stops on a whole line
    int offset = moved == lines ? total - lines * cellHeight : 0;
    if (offset > 0 && scrollback.offset() >= scrollback.storedLines()) {
        offset = 0;
    }
    state.scrollPixelOffset = offset;
    state.renderer.setScrollPixelOffset(offset);
    return moved != 0;
}

/** Keyboard/touch input and display rendering. */
int32_t ioTask(void* arg) {
    auto& state = *static_cast<TerminalState*>(arg);

    while (!state.shellFinished) {
        state.renderer.prepare();

        const bool shown = state.renderer.isShown();
        // Keys belong to whichever window is on top, so they are left alone while that is not this one.
        const bool focused = state.renderer.hasFocus();
        state.keyboards.setExclusive(focused);

        bool resized = false;
        if (!state.renderer.updateSize(resized)) {
            LOG_E(TAG, "Failed to resize");
            state.stopRequested = true;
            break;
        }
        if (resized) {
            state.newSize = packTerminalSize(state.renderer.columns(), state.renderer.rows());
        }

        // A scroll replaces every row at once, so the renderer is told to repaint rather than rely
        // on its per-cell comparison.
        state.keyHandled = false;
        bool viewMoved = focused && state.keyboards.pump(handleKey, &state);
        TerminalKey key;
        while (state.keys != nullptr && xQueueReceive(state.keys, &key, 0) == pdTRUE) {
            if (handleKey(key.key, key.ctrl, key.alt, &state)) {
                viewMoved = true;
            }
        }
        // Keys scroll by whole lines
        if (state.keyHandled && state.scrollPixelOffset != 0) {
            state.scrollPixelOffset = 0;
            state.renderer.setScrollPixelOffset(0);
        }
        const int scrollPixels = state.renderer.takeScrollPixels();
        if (scrollPixels != 0 && scrollByPixels(state, scrollPixels)) {
            viewMoved = true;
        }

        // Settings change while the settings app covers the terminal, so they apply when it's shown again
        bool settingsChanged = false;
        if (shown) {
            const uint32_t revision = tt::settings::terminal::getRevision();
            if (revision != state.settingsRevision) {
                state.settingsRevision = revision;
                applySettings(state, tt::settings::terminal::get());
                settingsChanged = true;
            }
        }

        state.renderer.render(viewMoved || settingsChanged || resized);

        if (!state.stopRequested && state.touchToExit && state.touch.touched(!state.keyboards.empty())) {
            LOG_I(TAG, "Touch detected - stopping");
            state.stopRequested = true;
        }

        // runShell() notifies this task when output arrives, so it is drawn without waiting out the interval
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(RENDER_INTERVAL_MS));
    }

    // Without a frame there is nothing to draw on, but runShell() still notifies this task
    while (!state.shellFinished) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(RENDER_INTERVAL_MS));
    }

    // The shell's last output can arrive after the final pass above, so draw once more
    state.renderer.render(false);
    return 0;
}

/**
 * Runs @a work on the file operations task and waits for it.
 * The app's task has its stack in external RAM, so it must not access files.
 */
template <typename Work>
bool runOnFileOperationsTask(Work work) {
    if (file_ops_is_worker()) {
        work();
        return true;
    }
    TaskEventGroup group {};
    task_event_group_construct(&group);
    FileOpsSubscription subscription {};
    bool completed = false;
    file_ops_tag(&subscription, "terminal");
    if (file_ops_subscribe(&subscription, &group) == ERROR_NONE) {
        // The work lives on this stack, so it has to finish before returning
        if (file_ops_queue([](void* context) { (*static_cast<Work*>(context))(); }, &work, &subscription) == ERROR_NONE) {
            completed = file_ops_await(&subscription, portMAX_DELAY) == ERROR_NONE;
        }
        file_ops_unsubscribe(&subscription);
    }
    task_event_group_destruct(&group);
    return completed;
}

} // namespace

void runTerminal(Device* display, TerminalRenderer& renderer, bool touchToExit, const char* scriptPath, void (*onSettingsRequested)(), QueueHandle_t keys) {
    uint32_t settingsRevision = 0;
    tt::settings::terminal::TerminalSettings settings;
    std::unique_ptr<BinFont, decltype(&tt::lvgl::closeMonoFont)> font(nullptr, tt::lvgl::closeMonoFont);
    // get() loads the settings on its first call. After that, the I/O task gets them from memory.
    runOnFileOperationsTask([&] {
        settingsRevision = tt::settings::terminal::getRevision();
        settings = tt::settings::terminal::get();
        font.reset(tt::lvgl::loadMonoFont(settings.fontSize));
        if (font == nullptr && settings.fontSize != 0) {
            LOG_W(TAG, "No font of %u px, using the system size", static_cast<unsigned>(settings.fontSize));
            font.reset(tt::lvgl::loadMonoFont());
        }
    });
    if (font == nullptr) {
        LOG_E(TAG, "Failed to load font");
        return;
    }
    renderer.setFont(font.get());

    const std::unique_ptr<vterm_session_t, decltype(&vterm_destroy)> session(vterm_create(), vterm_destroy);
    if (session == nullptr) {
        LOG_E(TAG, "Failed to create the vterm session");
        return;
    }

    TerminalState state(session.get(), renderer, touchToExit, keys);
    state.settingsRevision = settingsRevision;
    state.settingsRequested = onSettingsRequested;
    renderer.setSession(session.get(), &state.scrollback);

    if (!renderer.begin(display)) {
        LOG_E(TAG, "Renderer failed to start");
        return;
    }

    // Tell vterm the real drawable size, which may be smaller than its compiled-in grid.
    vterm_set_size_override(session.get(), renderer.rows(), renderer.columns());

    // History of lines that scroll off the top. vterm discards them, so the callback below catches
    // each one while it is still readable. Failure is not fatal; the terminal simply has no scrollback.
    if (settings.scrollbackLines > 0 && state.scrollback.begin(renderer.maxColumns(), settings.scrollbackLines)) {
        vterm_set_scroll_callback(session.get(), captureTopLine, &state.scrollback);
    }

    applySettings(state, settings);
    renderer.render(true);

    // Input, drawing and the touch-to-exit gesture run on their own task, so that all three keep
    // working while this one is blocked draining the shell app. See ioTask().
    TaskHandle_t ioHandle = nullptr;
    Thread* ioThread = thread_alloc_full("terminal-io", IO_TASK_STACK, ioTask, &state, tskNO_AFFINITY);
    if (ioThread != nullptr) {
        thread_set_priority(ioThread, IO_TASK_PRIORITY);
        thread_set_stack_external(ioThread, true);
        if (thread_start(ioThread) == ERROR_NONE) {
            ioHandle = thread_get_task_handle(ioThread);
        }
    }
    if (ioHandle == nullptr) {
        LOG_E(TAG, "I/O task failed to start - the terminal cannot run");
    } else {
#ifdef ESP_PLATFORM
        esp_log_level_set("ELF", ESP_LOG_WARN);
#endif
        runShell(session.get(), renderer.columns(), renderer.rows(), &state.newSize, &state.stopRequested, ioHandle, scriptPath);
        state.shellFinished = true;
        xTaskNotifyGive(ioHandle);
#ifdef ESP_PLATFORM
        esp_log_level_set("ELF", ESP_LOG_INFO);
#endif
    }

    if (ioThread != nullptr) {
        if (ioHandle != nullptr) {
            thread_join(ioThread, portMAX_DELAY, pdMS_TO_TICKS(10));
        }
        thread_free(ioThread);
    }

    renderer.end();

    LOG_I(TAG, "Terminal stopped");
}
