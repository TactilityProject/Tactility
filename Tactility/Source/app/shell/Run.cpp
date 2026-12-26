#include <Tactility/app/shell/Run.h>

#include "tactility/memory.h"

#include <Tactility/app/shell/Shell.h>
#include <Tactility/app/shell/ShellFs.h>
#include <Tactility/app/shell/shell/sh_port.h>

#include <app/event.h>
#include <app/io.h>
#include <app/manager.h>
#include <app/scheduler.h>
#include <app/signal.h>
#include <app/start.h>
#include <app/stream.h>

#include <tactility/error.h>
#include <tactility/filesystem/fs.h>
#include <tactility/freertos/task.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>

#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <Tactility/app/shell/shell/sh_stdio.h>

constexpr auto* TAG = "Shell";

int runScript(const char* resolvedPath, int argc, char** argv) {
    struct stat info;
    if (stat(resolvedPath, &info) != 0 || info.st_size < 0) {
        printf("%s: cannot read\n", resolvedPath);
        return 1;
    }

    // +1 to NUL-terminate; file_read_binary() fills a caller-owned buffer, not one of its own.
    const size_t capacity = static_cast<size_t>(info.st_size);
    auto* source = static_cast<char*>(malloc(capacity + 1));
    if (source == nullptr) {
        printf("%s: cannot read\n", resolvedPath);
        return 1;
    }

    size_t size = capacity;
    if (file_read_binary(resolvedPath, reinterpret_cast<uint8_t*>(source), &size) != ERROR_NONE) {
        free(source);
        printf("%s: cannot read\n", resolvedPath);
        return 1;
    }
    source[size] = '\0';

    const int status = Shell::runScriptSource(source, argc, argv);
    free(source);
    return status;
}

bool isOwnInputData() {
    termios attributes {};
    return tcgetattr(STDIN_FILENO, &attributes) == 0 && (attributes.c_iflag & ICRNL) == 0;
}

namespace {

/**
 * True if `argument` should be made absolute before a loaded binary sees it: a path that exists,
 * or one whose parent directory exists (a file about to be created, e.g. `wget url out.txt`).
 *
 * Strict on purpose: rewriting anything filename-shaped would turn `vistep 3` into
 * `vistep /sdcard/3`. Existence is the only reliable signal, since patterns/numbers/subcommands
 * look just like bare filenames.
 */
bool shouldMakeAbsolute(const char* argument, char* out, size_t outSize) {
    if (argument[0] == '\0' || argument[0] == '-' || argument[0] == '/') {
        return false;
    }

    // Reject anything carrying a character a path would not: ':' from URLs, '*'/'?' from patterns.
    for (const char* p = argument; *p != '\0'; p++) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == ':' || c == '*' || c == '?' || c == ' ' || c == '\t' || c < 0x20) {
            return false;
        }
    }

    char candidate[FILE_MAX_PATH_STRING_LENGTH];
    if (!ShellFs::resolvePath(argument, candidate, sizeof(candidate))) {
        return false;
    }

    if (path_exists(candidate)) {
        snprintf(out, outSize, "%s", candidate);
        return true;
    }

    // Not present: only rewrite if it names a file in a directory that exists and looks like a
    // filename (has '/' or an extension), keeping `grep hello`/`vistep 3` from being treated as paths.
    const bool hasSeparator = strchr(argument, '/') != nullptr;
    const char* dot = strrchr(argument, '.');
    const bool hasExtension = dot != nullptr && dot != argument && dot[1] != '\0';
    if (!hasSeparator && !hasExtension) {
        return false;
    }

    char parent[FILE_MAX_PATH_STRING_LENGTH];
    snprintf(parent, sizeof(parent), "%s", candidate);
    char* lastSlash = strrchr(parent, '/');
    if (lastSlash == nullptr) {
        return false;
    }
    if (lastSlash == parent) {
        parent[1] = '\0';  // the root itself
    } else {
        *lastSlash = '\0';
    }

    if (!directory_exists(parent)) {
        return false;
    }

    snprintf(out, outSize, "%s", candidate);
    return true;
}

// How often the pump loop below checks for a new keystroke while a launched app instance runs.
constexpr uint32_t APP_PUMP_INTERVAL_MS = 10;
constexpr char CTRL_C = 0x03;
// How often a script that only runs builtins checks for signals and keys
constexpr TickType_t INTERRUPT_CHECK_INTERVAL_TICKS = pdMS_TO_TICKS(50);

// Returned by runApp() when the child never started, as opposed to a real exit status.
constexpr int RUN_APP_START_FAILED = -1;

// Of the shell that runs on this thread, as several can run at the same time
thread_local bool lastByteWasNewline = true;
/** 128 + the signal that ends the script, or 0 */
thread_local int interruptStatus = 0;
thread_local TickType_t lastInterruptCheck = 0;

/**
 * Apps can share stdout and stderr (e.g. esp-idf with newlib). A child that waits for room in its stream
 * holds their lock, so fwrite() would wait for the child while the child waits for this task.
 */
void writeWithoutLock(int fd, const uint8_t* data, size_t size) {
    while (size > 0) {
        const ssize_t written = app_io_write(fd, data, size);
        if (written <= 0) {
            return;
        }
        data += written;
        size -= static_cast<size_t>(written);
    }
}

/**
 * Copies what a child wrote to one of its output streams to `target`, which may be redirected.
 * @param[in] targetFd see sh_stream_fd()
 */
void drainOutput(AppStream& stream, FILE* target, int targetFd, uint8_t* buffer, size_t size) {
    size_t n;
    while ((n = app_stream_read(&stream, buffer, size)) > 0) {
        if (targetFd == STDOUT_FILENO || targetFd == STDERR_FILENO) {
            writeWithoutLock(targetFd, buffer, n);
        } else {
            fwrite(buffer, 1, n, target);   // byte-counted: output may contain NUL bytes
        }
        lastByteWasNewline = buffer[n - 1] == '\n';
    }
}

/** The rest of the shell's own stdin, when that is data instead of the keys of a terminal */
struct StoredInput {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    FILE* file;
    FILE* originalStdin;
};

// Of the shell that runs on this thread, nullptr without one
thread_local StoredInput* storedInput = nullptr;

constexpr size_t MAX_KEYS = 4096;

/**
 * The keys that this shell read from its terminal while a command ran. runApp() keeps what it passed on to the command
 * at the start, because the command can leave some of it unread. nullptr without keys.
 */
thread_local tt::std::vector<char>* keys = nullptr;

/** @param[in,out] passedOn the number of keys that the command got */
void addKey(char key, size_t& passedOn) {
    if (keys == nullptr) {
        keys = tt::newObject<tt::std::vector<char>>();
        if (keys == nullptr) {
            return;
        }
    }
    if (keys->size() >= MAX_KEYS && passedOn > MAX_KEYS / 2) {
        // The command most likely read the oldest ones
        const size_t excess = passedOn - MAX_KEYS / 2;
        keys->erase(keys->begin(), keys->begin() + static_cast<ptrdiff_t>(excess));
        passedOn -= excess;
    }
    if (keys->size() < MAX_KEYS) {
        keys->push_back(key);
    }
}

void removeKeys(size_t count) {
    if (keys == nullptr) {
        return;
    }
    if (count < keys->size()) {
        keys->erase(keys->begin(), keys->begin() + static_cast<ptrdiff_t>(count));
    } else {
        tt::deleteObject(keys);
        keys = nullptr;
    }
}

/** @return the size of the terminal that @a fd leads to, or an empty one */
AppWindowSize getWindowSize(int fd) {
    AppWindowSize size {};
    if (fd >= 0) {
        app_io_ioctl(fd, APP_IOCTL_GET_WINDOW_SIZE, &size);
    }
    return size;
}

/** The end of a terminal's input means that the terminal was closed. Without a terminal, e.g. in a boot script, it only means that there is no input. */
bool hasTerminal() {
    return getWindowSize(STDIN_FILENO).columns != 0;
}

/** Keeps the keys for whatever reads them next, except for Ctrl+C */
void readKeysOfBusyScript() {
    uint32_t state = 0;
    while (app_io_poll(STDIN_FILENO, &state) == ERROR_NONE && (state & APP_FILE_READABLE) != 0 && !isOwnInputData()) {
        char key = 0;
        if (app_io_read(STDIN_FILENO, &key, 1) != 1) {
            if (hasTerminal()) {
                interruptScript(SIGHUP);
            }
            return;
        }
        if (key == CTRL_C) {
            removeKeys(MAX_KEYS);
            interruptScript(SIGINT);
            return;
        }
        size_t passedOn = 0;
        addKey(key, passedOn);
    }
}

void passOnKeys(AppStream& stream, size_t& passedOn) {
    if (keys != nullptr && passedOn < keys->size()) {
        passedOn += app_stream_write(&stream, keys->data() + passedOn, keys->size() - passedOn);
    }
}

/** Doesn't use the C library for stdin, because that can end the shell for a signal while a child uses its streams */
bool copyOwnInput(FILE* target, uint8_t* buffer, size_t size) {
    ssize_t length;
    while ((length = app_io_read(STDIN_FILENO, buffer, size)) > 0) {
        if (fwrite(buffer, 1, static_cast<size_t>(length), target) != static_cast<size_t>(length)) {
            return false;
        }
    }
    return true;
}

/**
 * Moves the rest of the shell's own stdin to a temporary file and redirects stdin to it.
 * What a command doesn't read can then be given back for the next one.
 */
bool storeOwnInput(uint8_t* buffer, size_t size) {
    auto* stored = static_cast<StoredInput*>(malloc(sizeof(StoredInput)));
    if (stored == nullptr) {
        return false;
    }
    sh_port_tmpfile(0, stored->path, sizeof(stored->path));
    FILE* file = fopen(stored->path, "wb");
    bool isStored = file != nullptr && copyOwnInput(file, buffer, size);
    if (file != nullptr) {
        isStored = fclose(file) == 0 && isStored;
    }
    stored->file = isStored ? fopen(stored->path, "rb") : nullptr;
    if (stored->file == nullptr) {
        LOG_E(TAG, "Failed to store input in %s", stored->path);
        remove(stored->path);
        free(stored);
        return false;
    }
    stored->originalStdin = stdin;
    stdin = stored->file;
    storedInput = stored;
    return true;
}

/** What a child reads when the shell's stdin is redirected to a file, which includes pipes */
struct RedirectedInput {
    FILE* source;
    uint8_t* chunk;
    size_t chunkSize;
    size_t length = 0;
    size_t offset = 0;
    bool done = false;
};

/** Writes as much as fits to the child's stdin, and closes it at the end of the file */
void feedInput(RedirectedInput& input, AppStream& stream) {
    while (!input.done) {
        if (input.offset == input.length) {
            input.offset = 0;
            input.length = fread(input.chunk, 1, input.chunkSize, input.source);
            if (input.length == 0) {
                app_stream_close(&stream);
                input.done = true;
                return;
            }
        }
        const size_t written = app_stream_write(&stream, input.chunk + input.offset, input.length - input.offset);
        if (written == 0) {
            return;
        }
        input.offset += written;
    }
}

/**
 * Gives back what the child didn't read, so `while read line; do command; done < file` reads every line.
 * @param[in] unused what the child read without using it
 */
void returnUnreadInput(RedirectedInput& input, AppStream& stream, size_t unused) {
    long unread = static_cast<long>(input.length - input.offset + unused);
    size_t n;
    while ((n = app_stream_read(&stream, input.chunk, input.chunkSize)) > 0) {
        unread += static_cast<long>(n);
    }
    if (unread > 0) {
        fseek(input.source, -unread, SEEK_CUR);
    }
}

/** Also handles the signals that arrived after the last poll, which would otherwise be lost */
void unsubscribeSignals(AppEventSubscription& subscription) {
    app_event_unsubscribe(&subscription);
    AppEvent event {};
    while (app_event_poll(&subscription, &event) == ERROR_NONE) {
        if (event.type == APP_EVENT_SIGNAL && (event.signal.sig == SIGINT || event.signal.sig == SIGHUP)) {
            interruptScript(event.signal.sig);
        } else if (event.type == APP_EVENT_CLOSE) {
            interruptScript(SIGTERM);
        }
    }
}

/**
 * Runs an app instance to completion, piping its stdio to/from this task's own, like a shell
 * piping a child process. `context` must already have its location and arguments set.
 *
 * Shared by runElf() and runFromMemory() so a registered command gets the same task/fd isolation
 * as a loaded ELF binary, instead of running inline on the shell's own task.
 *
 * @return the child's exit status, or RUN_APP_START_FAILED if it never started
 */
int runApp(AppStartContext& context) {
    bool isInputRedirected = sh_stream_fd(STDIN_FILENO) != STDIN_FILENO;
    const size_t STDIN_BUFFER_SIZE = isInputRedirected ? 1024 : 256;
    constexpr size_t STDOUT_BUFFER_SIZE = 1024;
    constexpr size_t STDERR_BUFFER_SIZE = 256;
    constexpr MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    auto* stdinBuffer = static_cast<uint8_t*>(memory_alloc_with_policy(2 * STDIN_BUFFER_SIZE, &policy));
    auto* stdoutBuffer = static_cast<uint8_t*>(memory_alloc_with_policy(STDOUT_BUFFER_SIZE, &policy));
    auto* stderrBuffer = static_cast<uint8_t*>(memory_alloc_with_policy(STDERR_BUFFER_SIZE, &policy));
    if (stdinBuffer == nullptr || stdoutBuffer == nullptr || stderrBuffer == nullptr) {
        memory_free(stdinBuffer);
        memory_free(stdoutBuffer);
        memory_free(stderrBuffer);
        return RUN_APP_START_FAILED;
    }

    AppStream stdinStream {};
    AppStream stdoutStream {};
    // Kept apart from stdout, so `$(...)` captures only a child's stdout, like any shell
    AppStream stderrStream {};

    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);

    // Best-effort: lets a child querying APP_IOCTL_GET_WINDOW_SIZE inherit this task's own,
    // rather than see unset since it has no real tty of its own. Read before the child exists
    // and passed into its binding, not set on the stream after app_start_with_context() returns:
    // a fast-finishing child's whole main() can already have run by the time that call returns,
    // so anything set afterwards can be too late for it to ever observe.
    // A redirected stream has none, which tells the child that it isn't a terminal.
    const int stdoutFd = sh_stream_fd(STDOUT_FILENO);
    const int stderrFd = sh_stream_fd(STDERR_FILENO);
    const AppWindowSize stdinSize = getWindowSize(sh_stream_fd(STDIN_FILENO));
    const AppWindowSize stdoutSize = getWindowSize(stdoutFd);
    const AppWindowSize stderrSize = getWindowSize(stderrFd);

    AppStreamBinding bindings[] = {
        { STDIN_FILENO, &stdinStream, stdinBuffer, STDIN_BUFFER_SIZE, &eventGroup, stdinSize, -1 },
        { STDOUT_FILENO, &stdoutStream, stdoutBuffer, STDOUT_BUFFER_SIZE, &eventGroup, stdoutSize, -1 },
        { STDERR_FILENO, &stderrStream, stderrBuffer, STDERR_BUFFER_SIZE, &eventGroup, stderrSize, -1 },
    };

    AppEventSubscription eventSub {};
    app_event_subscribe(&eventSub, &eventGroup);

    app_start_context_set_streams(&context, bindings, sizeof(bindings) / sizeof(bindings[0]));
    app_start_context_set_parent(&context, app_scheduler_current_app_id());

    AppInstanceId childId = 0;
    error_t result = app_start_with_context(&context, &childId);
    if (result != ERROR_NONE) {
        unsubscribeSignals(eventSub);
        task_event_group_destruct(&eventGroup);
        memory_free(stdinBuffer);
        memory_free(stdoutBuffer);
        memory_free(stderrBuffer);
        return RUN_APP_START_FAILED;
    }

    RedirectedInput input { .source = stdin, .chunk = stdinBuffer + STDIN_BUFFER_SIZE, .chunkSize = STDIN_BUFFER_SIZE };
    if (isInputRedirected) {
        // Before the first data is written
        app_io_set_cr_translation(childId, false);
    }

    // Polls stdin rather than blocking: a non-interactive/early-exiting child stops reading it, so
    // a plain read() would block forever with no way to notice the child exited.
    int32_t childResult = 2; // AppResultEventData's "Error"; used only if the loop below exits
                              // without observing the matching APP_EVENT_RESULT
    bool childDone = false;
    // Whether the shell's own stdin can still have keys for the child
    bool hasKeys = true;
    bool isHungUp = false;
    // Whether Ctrl+C was pressed and the child didn't read keys after it, which would mean that it used Ctrl+C as input
    bool isInterrupted = false;
    bool isInputLost = false;
    size_t passedOnKeys = 0;
    const auto dropKeys = [&] {
        removeKeys(MAX_KEYS);
        passedOnKeys = 0;
    };
    const auto hangUp = [&](int sig) {
        interruptScript(sig);
        dropKeys();
        app_stream_close(&stdinStream);
        // A child that doesn't stop at the end of its input, like an editor, stops at the signal
        app_signal_send(childId, sig);
        hasKeys = false;
        isHungUp = true;
    };
    const auto pressCtrlC = [&] {
        if (app_signal_is_isig_set(childId) || app_manager_get_state(childId) == APP_INSTANCE_STATE_STOPPED) {
            // Like a terminal, this drops what was typed before
            dropKeys();
            app_signal_send(childId, SIGINT);
            isInterrupted = true;
        } else {
            addKey(CTRL_C, passedOnKeys);
        }
    };
    // TODO: Consider PSRAM
    uint8_t drain[256];

    while (!childDone) {
        // A signal for this shell ends the child first, because the child uses the streams of this function
        if (!isHungUp) {
            app_signal_deliver_pending();
            if (interruptStatus != 0) {
                hangUp(interruptStatus - 128);
            }
        }

        if (isInputRedirected) {
            feedInput(input, stdinStream);
        } else {
            passOnKeys(stdinStream, passedOnKeys);
        }

        bool waited = false;
        if (hasKeys) {
            app_io_await(STDIN_FILENO, APP_FILE_WAIT_READABLE, pdMS_TO_TICKS(APP_PUMP_INTERVAL_MS));
            waited = true;
            // Awaiting can also succeed for data that was read before, and reading would then block
            uint32_t state = 0;
            const bool isReadable = app_io_poll(STDIN_FILENO, &state) == ERROR_NONE && (state & APP_FILE_READABLE) != 0;
            if (isReadable && isOwnInputData()) {
                hasKeys = false;
                if (!isInputRedirected) {
                    if (storeOwnInput(input.chunk, input.chunkSize)) {
                        isInputRedirected = true;
                        input.source = stdin;
                        app_io_set_cr_translation(childId, false);
                    } else {
                        app_stream_close(&stdinStream);
                        isInputLost = true;
                    }
                }
            } else if (isReadable) {
                char ch = 0;
                const ssize_t n = app_io_read(STDIN_FILENO, &ch, 1);
                if (n == 1) {
                    if (ch == CTRL_C) {
                        pressCtrlC();
                    } else {
                        addKey(ch, passedOnKeys);
                    }
                    if (!isInputRedirected) {
                        passOnKeys(stdinStream, passedOnKeys);
                    }
                } else if (hasTerminal()) {
                    // Our own stdin hung up (touch-to-exit): propagate to the child the same way.
                    hangUp(SIGHUP);
                } else {
                    hasKeys = false;
                    if (!isInputRedirected) {
                        app_stream_close(&stdinStream);
                    }
                }
            }
        }
        if (!waited) {
            vTaskDelay(pdMS_TO_TICKS(APP_PUMP_INTERVAL_MS));
        }

        drainOutput(stdoutStream, stdout, stdoutFd, drain, sizeof(drain));
        drainOutput(stderrStream, stderr, stderrFd, drain, sizeof(drain));

        AppEvent event {};
        while (app_event_poll(&eventSub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_RESULT && event.result.launch_id == childId) {
                childResult = event.result.result;
                childDone = true;
            } else if (event.type == APP_EVENT_SIGNAL && event.signal.sig == SIGINT) {
                pressCtrlC();
            } else if (!isHungUp && event.type == APP_EVENT_SIGNAL && event.signal.sig == SIGHUP) {
                hangUp(SIGHUP);
            } else if (event.type == APP_EVENT_CLOSE) {
                if (isHungUp) {
                    // The child didn't end for the earlier signal
                    app_signal_send(childId, SIGTERM);
                } else {
                    hangUp(SIGTERM);
                }
            }
        }
    }

    // The child may have exited right after its last write, before the loop above's last read.
    drainOutput(stdoutStream, stdout, stdoutFd, drain, sizeof(drain));
    drainOutput(stderrStream, stderr, stderrFd, drain, sizeof(drain));

    if (isInputRedirected) {
        returnUnreadInput(input, stdinStream, app_io_get_unused_input(childId));
    } else {
        size_t unread = app_io_get_unused_input(childId);
        size_t n;
        while ((n = app_stream_read(&stdinStream, drain, sizeof(drain))) > 0) {
            unread += n;
        }
        const size_t readKeys = passedOnKeys - std::min(unread, passedOnKeys);
        removeKeys(readKeys);
        if (readKeys > 0) {
            isInterrupted = false;
        }
    }

    // Must run before app_manager_stop() reaps the child: only app_stream_unsubscribe() guarantees
    // the fd binding is gone and no AppFileOps call is still in flight, which is what makes these
    // stack-local AppStreams safe to let go out of scope below.
    app_stream_unsubscribe(&stdinStream);
    app_stream_unsubscribe(&stdoutStream);
    app_stream_unsubscribe(&stderrStream);

    app_manager_stop(childId);

    unsubscribeSignals(eventSub);
    task_event_group_destruct(&eventGroup);

    memory_free(stdinBuffer);
    memory_free(stdoutBuffer);
    memory_free(stderrBuffer);

    if (isInterrupted) {
        interruptScript(SIGINT);
    }

    // A child can succeed without its input
    return isInputLost && childResult == 0 ? 1 : childResult;
}

} // namespace

int takeUnreadKey() {
    if (keys == nullptr) {
        return -1;
    }
    const auto key = static_cast<unsigned char>(keys->front());
    removeKeys(1);
    return key;
}

extern "C" int shell_bridge_read_char(void) {
    const bool isOwnInput = sh_stream_fd(STDIN_FILENO) == STDIN_FILENO;
    const int unreadKey = isOwnInput ? takeUnreadKey() : -1;
    const int character = unreadKey >= 0 ? unreadKey : fgetc(stdin);
    if (character == EOF) {
        // A signal ends the read before the script can check for it
        lastInterruptCheck = xTaskGetTickCount() - INTERRUPT_CHECK_INTERVAL_TICKS;
    } else if (character == CTRL_C && isOwnInput && !isOwnInputData()) {
        interruptScript(SIGINT);
        return EOF;
    }
    return character;
}

extern "C" int sh_port_interrupt_status(void) {
    if (interruptStatus != 0 || xTaskGetTickCount() - lastInterruptCheck < INTERRUPT_CHECK_INTERVAL_TICKS) {
        return interruptStatus;
    }
    if (app_scheduler_current_app_id() != 0) {
        // Lets tasks with a lower priority run, such as the idle task
        vTaskDelay(1);
        app_signal_deliver_pending();
        readKeysOfBusyScript();
    }
    lastInterruptCheck = xTaskGetTickCount();
    return interruptStatus;
}

void installSignalHandlers() {
    // The default action would end the app while its interpreter and children still use its memory
    for (const int sig : { SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGALRM, SIGUSR1, SIGUSR2, SIGTERM }) {
        signal(sig, interruptScript);
    }
}

void interruptScript(int sig) {
    // A signal that ends the shell isn't replaced by Ctrl+C
    if (!isShellEnding()) {
        interruptStatus = 128 + sig;
    }
}

void clearCtrlC() {
    if (!isShellEnding()) {
        interruptStatus = 0;
    }
}

bool isShellEnding() {
    return interruptStatus != 0 && interruptStatus != 128 + SIGINT;
}

void releaseStoredInput() {
    if (keys != nullptr) {
        app_io_set_unused_input(keys->size());
        removeKeys(MAX_KEYS);
    }
    if (storedInput == nullptr) {
        return;
    }
    stdin = storedInput->originalStdin;
    const long position = ftell(storedInput->file);
    fseek(storedInput->file, 0, SEEK_END);
    app_io_set_unused_input(static_cast<size_t>(ftell(storedInput->file) - position));
    fclose(storedInput->file);
    remove(storedInput->path);
    free(storedInput);
    storedInput = nullptr;
}

void endLineIfNeeded() {
    if (!lastByteWasNewline) {
        printf("\n");
        lastByteWasNewline = true;
    }
}

namespace {

// Shared by runElf() and runInstalled(): only how @a context is initialized differs, a manifest's
// stack/memory config for a registered app vs. none for a plain binary.
int runBinary(AppStartContext context, const char* resolvedPath, int argc, char** argv) {
    // Relative-looking arguments are made absolute before the binary sees them: ESP-IDF has no
    // per-process cwd for fopen() to resolve against (no chdir() at all), and the shell's own cwd
    // lives in ShellFs, meaning nothing to libc. shouldMakeAbsolute() decides which arguments qualify.
    char* rewritten[32];
    constexpr int STORAGE_COUNT = 8;
    // On the heap: the loader runs on this task's stack right after, and needs the room
    constexpr MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    auto* storage = static_cast<char*>(memory_alloc_with_policy((STORAGE_COUNT + 1) * FILE_MAX_PATH_STRING_LENGTH, &policy));
    if (storage == nullptr) {
        printf("%s: out of memory\n", argv[0]);
        return 126;
    }
    int stored = 0;

    const int passedArgc = (argc < static_cast<int>(sizeof(rewritten) / sizeof(rewritten[0])))
        ? argc
        : static_cast<int>(sizeof(rewritten) / sizeof(rewritten[0]));

    for (int i = 0; i < passedArgc; i++) {
        rewritten[i] = argv[i];

        // argv[0] is the binary itself, already resolved by the caller.
        if (i == 0 || stored >= STORAGE_COUNT) {
            continue;
        }

        char* slot = storage + stored * FILE_MAX_PATH_STRING_LENGTH;
        if (shouldMakeAbsolute(argv[i], slot, FILE_MAX_PATH_STRING_LENGTH)) {
            rewritten[i] = slot;
            stored++;
        }
    }

    // argv[0] is given as the resolved path too, so a binary that reopens itself still works.
    rewritten[0] = const_cast<char*>(resolvedPath);

    // $PWD lets a binary undo the rewriting above when it needs the name the user actually typed
    // (e.g. tar stripping /sdcard/test.sh back to test.sh before archiving it). Leaks into the
    // shell's own environment harmlessly, since the shell reads its cwd from ShellFs, not getenv.
    char* cwd = storage + STORAGE_COUNT * FILE_MAX_PATH_STRING_LENGTH;
    ShellFs::cwd(cwd, FILE_MAX_PATH_STRING_LENGTH);
    setenv("PWD", cwd, 1);

    // Output written by the binary should appear as it is produced rather than sitting in a buffer
    // until the binary happens to exit.
    fflush(stdout);

    app_start_context_set_arguments_ext(&context, passedArgc, rewritten);

    const int result = runApp(context);
    memory_free(storage);

    int exitCode;
    if (result == RUN_APP_START_FAILED) {
        // Covers both "not a valid/runnable ELF" and "references a symbol the firmware does not
        // export"; the loader logs specifics to the serial console.
        printf("%s: failed to load (see serial log for details)\n", argv[0]);
        exitCode = 126;
    } else {
        exitCode = result;
    }

    fflush(stdout);
    return exitCode;
}

} // namespace

int runElf(const char* resolvedPath, int argc, char** argv) {
    AppLocation location { APP_LOCATION_PATH, const_cast<char*>(resolvedPath) };
    return runBinary(app_start_context_for_location(location), resolvedPath, argc, argv);
}

int runInstalled(const char* id, const char* resolvedPath, int argc, char** argv) {
    AppStartContext context;
    if (app_start_context_from_id(id, &context) != ERROR_NONE) {
        printf("%s: not found\n", argv[0]);
        return 127;
    }
    // The manifest's own location string belongs to the install registry, which an uninstall can free before startup
    context.location = { APP_LOCATION_PATH, const_cast<char*>(resolvedPath) };
    return runBinary(context, resolvedPath, argc, argv);
}

int runFromMemory(const char* id, int argc, char** argv) {
    AppStartContext context;
    if (app_start_context_from_id(id, &context) != ERROR_NONE) {
        printf("%s: not found\n", id);
        return 127;
    }
    app_start_context_set_arguments_ext(&context, argc, argv);

    fflush(stdout);

    const int result = runApp(context);

    int exitCode;
    if (result == RUN_APP_START_FAILED) {
        printf("%s: failed to start (see serial log for details)\n", id);
        exitCode = 126;
    } else {
        exitCode = result;
    }

    fflush(stdout);
    return exitCode;
}
