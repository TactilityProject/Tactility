#include <Tactility/app/shell/LineEditor.h>
#include <Tactility/app/shell/Shell.h>
#include <Tactility/app/shell/ShellFs.h>
#include <Tactility/app/shell/Run.h>

#include <app/io.h>
#include <app/manifest.h>
#include <app/signal.h>

#include <tactility/filesystem/fs.h>

#include <tactility/memory.h>
#include <tactility/freertos/freertos.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <termios.h>
#include <unistd.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

extern "C" {
#include <Tactility/app/shell/shell/sh_port.h>
}
#include <Tactility/app/shell/shell/sh_stdio.h>

// A task with its stack in PSRAM can't write to internal flash, unless flash operations keep the cache enabled
#ifdef CONFIG_SPI_FLASH_AUTO_SUSPEND
constexpr uint16_t STACK_MEMORY_CAPABILITY = MEMORY_CAPABILITY_EXTERNAL;
#else
constexpr uint16_t STACK_MEMORY_CAPABILITY = 0;
#endif

namespace tt::app::shell {

/*
 * Cyan, to set it apart from output.
 *
 * The escapes cost no screen columns but do count towards strlen(), so LineEditor measures the
 * prompt with printableWidth() rather than strlen(): every wrap calculation there is in columns.
 */
constexpr auto* PROMPT = "\x1B[96m$\x1B[0m ";

// Mirrors a real terminal's ioctl(fd, TIOCGWINSZ, ...) idiom: try each stdio fd in turn, since
// whichever ones are piped to the terminal app depends on the caller (see app_stream_bind_alias_fd
// in terminal/Shell.cpp, which aliases stderr onto the same stream as stdout).
int getTerminalColumns() {
    AppWindowSize size {};
    if (app_io_ioctl(STDIN_FILENO, APP_IOCTL_GET_WINDOW_SIZE, &size) == ERROR_NONE ||
        app_io_ioctl(STDOUT_FILENO, APP_IOCTL_GET_WINDOW_SIZE, &size) == ERROR_NONE ||
        app_io_ioctl(STDERR_FILENO, APP_IOCTL_GET_WINDOW_SIZE, &size) == ERROR_NONE) {
        return size.columns;
    }
    return 0;
}

/** Whether argv is "<name> -c <command> [arguments...]", which runs the command instead of a script or session */
bool isCommandMode(int argc, char* argv[]) {
    return argc >= 3 && strcmp(argv[1], "-c") == 0;
}

/** Runs the command of "<name> -c <command> [name [arguments...]]": like sh -c, the arguments after it become $0..$N */
int runCommandMode(int argc, char* argv[]) {
    char* defaultArguments[] = { argv[0] };
    if (argc > 3) {
        return Shell::runScriptSource(argv[2], argc - 3, argv + 3);
    }
    return Shell::runScriptSource(argv[2], 1, defaultArguments);
}

int main(int argc, char* argv[]) {
    // Unbuffered so typed characters and command output appear as they are written rather than at
    // the next newline or flush. This app's stdout is a pipe, not a tty, so libc would otherwise
    // fully buffer it.
    setvbuf(stdout, nullptr, _IONBF, 0);

    installSignalHandlers();

    sh_state interpreter;
    Shell::init(interpreter);

    if (isCommandMode(argc, argv)) {
        const int status = runCommandMode(argc, argv);
        sh_state_free(&interpreter);
        return status;
    }

    // The session reads Ctrl+C as a key, so a shell that runs this one doesn't send it as SIGINT
    termios attributes {};
    if (tcgetattr(STDIN_FILENO, &attributes) == 0) {
        attributes.c_lflag &= ~ISIG;
        tcsetattr(STDIN_FILENO, TCSANOW, &attributes);
    }

    // "<name> <script> [arguments...]" runs the script first, like a command that is typed in the session
    if (argc >= 2) {
        int found = 0;
        Shell::runCommand(argc - 1, argv + 1, &found);
        if (found == 0) {
            printf("shell: %s: not found\n", argv[1]);
        }
        endLineIfNeeded();
    }

    puts("Type 'exit' to quit shell.");

    // Heap-allocated: its history buffer is several KB, which the interpreter needs on the stack
    constexpr MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    void* editorMemory = memory_alloc_with_policy(sizeof(LineEditor), &policy);
    if (editorMemory == nullptr) {
        puts("shell: out of memory");
        sh_state_free(&interpreter);
        return 1;
    }
    auto* editor = new (editorMemory) LineEditor();
    editor->setTerminalColumns(getTerminalColumns());
    editor->begin(PROMPT);

    // Blocks until a byte arrives or the terminal app running this one closes its end (touch to
    // exit), which read() reports the same way any closed pipe does: 0, ending this loop. Typing
    // `exit` ends it too: the interpreter's own builtin (sh_builtins.c) sets a flag that Shell::execute()
    // has no way to unwind past on its own, so it's checked here after every line.
    char c;
    const auto readKey = [&c] {
        const int unreadKey = takeUnreadKey();
        if (unreadKey >= 0) {
            c = static_cast<char>(unreadKey);
            return true;
        }
        return read(STDIN_FILENO, &c, 1) == 1;
    };
    while (readKey()) {
        const char* line = nullptr;
        // The window of the terminal can be resized
        editor->setTerminalColumns(getTerminalColumns());
        if (editor->feed(c, &line)) {
            Shell::execute(interpreter, line);
            // Print \n if output didn't end with it, to make the shell more readable.
            endLineIfNeeded();
            if (interpreter.exiting != 0 || isShellEnding()) {
                break;
            }
            editor->begin(PROMPT);
        }
    }

    editor->~LineEditor();
    memory_free(editorMemory);

    // The read above can end for a signal that wasn't delivered yet
    app_signal_deliver_pending();
    const int exitCode = isShellEnding() ? sh_port_interrupt_status() : interpreter.exit_code;
    sh_state_free(&interpreter);
    releaseStoredInput();
    return exitCode;
}

extern const ::AppManifest manifest = {
    .id = "shell",
    .name = "Shell",
    .category = APP_CATEGORY_SYSTEM,
    .location = {  .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(main) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    .stack = { .depth = 8192, .desired_memory_capability = STACK_MEMORY_CAPABILITY },
};

static int32_t shMain(int argc, char* argv[]) {
    installSignalHandlers();

    if (isCommandMode(argc, argv)) {
        return runCommandMode(argc, argv);
    }

    if (argc < 2) {
        printf("usage: sh <script> [args...]\n       sh -c <command> [name [args...]]\n");
        return 1;
    }

    char resolved[FILE_MAX_PATH_STRING_LENGTH];
    if (!ShellFs::resolvePath(argv[1], resolved, sizeof(resolved))) {
        printf("sh: %s: path too long\n", argv[1]);
        return 1;
    }

    if (!path_exists(resolved)) {
        printf("sh: %s: not found\n", argv[1]);
        return 1;
    }

    // Shift so the script sees itself as $0 and its own arguments as $1..$N.
    return runScript(resolved, argc - 1, argv + 1);
}

extern const ::AppManifest sh_manifest = {
    .id = "sh",
    .name = "sh",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(shMain) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    .stack = { .depth = 8192, .desired_memory_capability = 0 },
};

}
