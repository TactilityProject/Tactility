#include "doctest.h"

#include <app/io.h>
#include <app/loader.h>
#include <app/manager.h>
#include <app/scheduler.h>
#include <app/signal.h>
#include <app/start.h>
#include <app/stream.h>

#include <service/manager.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/delay.h>
#include <tactility/filesystem/fs.h>
#include <tactility/paths.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

extern ServiceManifest app_internal_loader_service_manifest;

namespace tt::app::shell { extern const ::AppManifest sh_manifest; extern const ::AppManifest manifest; }
namespace coreutils::cat { extern const ::AppManifest manifest; }
namespace coreutils::wc { extern const ::AppManifest manifest; }

namespace {

/** Copies stdin to stdout */
int32_t copyMain(int, char*[]) {
    char buffer[100];
    ssize_t length;
    while ((length = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0) {
        for (ssize_t offset = 0; offset < length;) {
            const ssize_t written = write(STDOUT_FILENO, buffer + offset, static_cast<size_t>(length - offset));
            if (written <= 0) {
                return 1;
            }
            offset += written;
        }
    }
    return 0;
}

int32_t idleMain(int, char*[]) {
    return 0;
}

/** Runs long enough for the shell to notice its own stdin */
int32_t wait100Main(int, char*[]) {
    usleep(100000);
    return 0;
}

/** Reads its stdin slower than a file can be read */
int32_t slowMain(int, char*[]) {
    char buffer[64];
    ssize_t length;
    while ((length = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0) {
        write(STDOUT_FILENO, buffer, static_cast<size_t>(length));
        usleep(2000);
    }
    return 0;
}

/** Ends for a signal only */
int32_t waitMain(int, char*[]) {
    while (true) {
        usleep(10000);
    }
}

/** Ends for SIGTERM, but not when the terminal is closed */
int32_t stayMain(int, char*[]) {
    signal(SIGHUP, SIG_IGN);
    while (true) {
        usleep(10000);
    }
}

/** Sends SIGHUP to the shell that runs it, which is the app that started right before it */
int32_t hangUpMain(int, char*[]) {
    app_signal_send(app_scheduler_current_app_id() - 1, SIGHUP);
    return 0;
}

/** Reads until feof() */
int32_t endMain(int, char*[]) {
    char buffer[10];
    size_t total = 0;
    for (int i = 0; i < 100 && !feof(stdin); i++) {
        total += fread(buffer, 1, sizeof(buffer), stdin);
    }
    printf("%d %d %d", static_cast<int>(total), feof(stdin) != 0, ferror(stdin) != 0);
    clearerr(stdin);
    printf(" %d\n", feof(stdin) != 0);
    return 0;
}

/** Reads one character twice, and leaves the rest */
int32_t peekMain(int, char*[]) {
    ungetc(fgetc(stdin), stdin);
    char character = 0;
    const size_t count = fread(&character, 1, 1, stdin);
    printf("%d%c\n", static_cast<int>(count), character);
    return 0;
}

struct Terminal {
    AppWindowSize size {};
    /** How long the terminal stays open, when the script doesn't end before */
    int openMillis = 10000;
    /** When the keys are typed */
    int typeMillis = 0;
    std::string keys;
    std::string output;
    /** Sent when `openMillis` elapsed, instead of closing the terminal */
    int signal = 0;
    /** Sent 200 ms after `signal` */
    int nextSignal = 0;
    /** Without it, the script has no stdin */
    bool isOpen = true;
};

std::string readFile(const std::string& path) {
    std::string content;
    FILE* file = fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return content;
    }
    int character;
    while ((character = fgetc(file)) != EOF) {
        content += static_cast<char>(character);
    }
    fclose(file);
    return content;
}

/** Runs a script with "sh -c" in the folder for temporary files, with `input` in the file "in". @return the content of the file "out" */
std::string runScript(const std::string& script, const std::string& input, Terminal* terminalOptions = nullptr) {
    Terminal defaultOptions;
    Terminal& options = terminalOptions != nullptr ? *terminalOptions : defaultOptions;
    if (service_manager_find_instance(APP_LOADER_MEMORY_SERVICE_ID) == nullptr) {
        service_manager_add(&app_internal_loader_service_manifest, /*auto_start=*/true);
    }
    char temp[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(paths_get_temp_path(temp, sizeof(temp)), ERROR_NONE);
    directory_make(temp, true);
    const std::string folder = temp;
    FILE* file = fopen((folder + "/in").c_str(), "wb");
    REQUIRE(file != nullptr);
    fwrite(input.data(), 1, input.size(), file);
    fclose(file);

    static const AppManifest copyManifest { "test.copy", "copy", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(copyMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest idleManifest { "test.idle", "idle", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(idleMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest slowManifest { "test.slow", "slow", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(slowMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest waitManifest { "test.wait", "wait", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(waitMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest wait100Manifest { "test.wait100", "wait100", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(wait100Main) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest endManifest { "test.end", "end", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(endMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest peekManifest { "test.peek", "peek", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(peekMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest stayManifest { "test.stay", "stay", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(stayMain) }, APP_MANIFEST_FLAG_HEADLESS };
    static const AppManifest hangUpManifest { "test.hangup", "hangup", APP_CATEGORY_SYSTEM, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(hangUpMain) }, APP_MANIFEST_FLAG_HEADLESS };
    const AppManifest* manifests[] = { &stayManifest, &hangUpManifest, &peekManifest, &wait100Manifest, &copyManifest, &idleManifest, &slowManifest, &waitManifest, &endManifest, &tt::app::shell::sh_manifest, &tt::app::shell::manifest, &coreutils::cat::manifest, &coreutils::wc::manifest };
    for (const auto* manifest : manifests) {
        REQUIRE_EQ(app_manager_add(manifest), ERROR_NONE);
    }

    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    // The terminal
    uint8_t storage[16];
    AppStream terminal {};
    uint8_t outputStorage[256];
    AppStream outputStream {};
    const AppStreamBinding bindings[] = {
        { STDIN_FILENO, &terminal, storage, sizeof(storage), &eventGroup, options.size, -1 },
        { STDOUT_FILENO, &outputStream, outputStorage, sizeof(outputStorage), &eventGroup, options.size, STDERR_FILENO },
    };
    const auto readOutput = [&] {
        char buffer[64];
        size_t length;
        while ((length = app_stream_read(&outputStream, buffer, sizeof(buffer))) > 0) {
            options.output.append(buffer, length);
        }
    };
    const std::string command = "cd " + folder + "; " + script;
    const char* arguments[] = { "sh", "-c", command.c_str(), nullptr };
    AppStartContext context = app_start_context_for_manifest(&tt::app::shell::sh_manifest);
    app_start_context_set_arguments(&context, arguments);
    app_start_context_set_streams(&context, options.isOpen ? bindings : bindings + 1, options.isOpen ? 2 : 1);
    AppInstanceId id = 0;
    REQUIRE_EQ(app_start_with_context(&context, &id), ERROR_NONE);
    size_t typed = 0;
    for (int i = 0; i < options.openMillis / 10 && app_manager_get_state(id) != APP_INSTANCE_STATE_STOPPED; i++) {
        if (options.isOpen && i * 10 >= options.typeMillis) {
            typed += app_stream_write(&terminal, options.keys.data() + typed, options.keys.size() - typed);
        }
        readOutput();
        delay_millis(10);
    }
    // Ends a command that still waits for a key
    const bool isStopped = app_manager_get_state(id) == APP_INSTANCE_STATE_STOPPED;
    if (options.signal != 0) {
        app_signal_send(id, options.signal);
    } else if (options.isOpen) {
        app_stream_close(&terminal);
    }
    if (options.nextSignal != 0) {
        delay_millis(200);
        CHECK_NE(app_manager_get_state(id), APP_INSTANCE_STATE_STOPPED);
        app_signal_send(id, options.nextSignal);
    }
    for (int i = 0; i < 500 && app_manager_get_state(id) != APP_INSTANCE_STATE_STOPPED; i++) {
        readOutput();
        delay_millis(10);
    }
    readOutput();
    if (options.openMillis == Terminal().openMillis) {
        CHECK(isStopped);
    } else {
        CHECK_FALSE(isStopped);
        CHECK_EQ(app_manager_get_state(id), APP_INSTANCE_STATE_STOPPED);
    }
    if (options.isOpen) {
        app_stream_unsubscribe(&terminal);
    }
    app_stream_unsubscribe(&outputStream);
    task_event_group_destruct(&eventGroup);
    for (const auto* manifest : manifests) {
        app_manager_remove(manifest->id);
    }

    const std::string output = readFile(folder + "/out");
    remove((folder + "/in").c_str());
    remove((folder + "/out").c_str());
    return output;
}

} // namespace

TEST_CASE("shell: a command reads a file or a pipe as its stdin") {
    CHECK_EQ(runScript("test.copy < in > out", "one\r\ntwo"), "one\r\ntwo");
    CHECK_EQ(runScript("echo one | test.copy > out", ""), "one\n");
    CHECK_EQ(runScript("test.copy < in | test.copy | test.copy > out", "one\n"), "one\n");
    CHECK_EQ(runScript("test.copy < in > out; echo $? >> out", ""), "0\n");
}

TEST_CASE("shell: cat and wc read their stdin, also after another command reached the end of its own") {
    CHECK_EQ(runScript("{ cat < in; cat < in; cat < in | wc; } > out", "one two\nthree\n"), "one two\nthree\none two\nthree\n2 3 14\n");
}

TEST_CASE("shell: input larger than the buffers") {
    std::string input;
    for (int i = 0; i < 5000; i++) {
        input += static_cast<char>(i % 251);
    }
    CHECK(runScript("test.copy < in > out", input) == input);
}

TEST_CASE("shell: a command leaves the input it doesn't read") {
    CHECK_EQ(runScript("while read line; do test.idle && echo \"[$line]\"; done < in > out", "1\n2\n3\n"), "[1]\n[2]\n[3]\n");
    CHECK_EQ(runScript("{ read line; test.copy; } < in > out", "1\n2\n3\n"), "2\n3\n");
    CHECK_EQ(runScript("{ test.peek; test.copy; } < in > out", "123\n"), "11\n23\n");
}

TEST_CASE("shell: more copies its input when the output isn't a terminal") {
    CHECK_EQ(runScript("more in > out", "1\n2\n"), "1\n2\n");
    CHECK_EQ(runScript("more < in > out", "1\n2\n"), "1\n2\n");
    CHECK_EQ(runScript("echo one | more | test.copy > out", ""), "one\n");
    CHECK_EQ(runScript("more missing 2> /dev/null; echo $? > out", ""), "1\n");
    CHECK_EQ(runScript("sh -c 'more' < in > out", "1\n2\n"), "1\n2\n");
    CHECK_EQ(runScript("more in > /dev/full; echo $? > out", "1\n"), "1\n");
    Terminal terminal { .size = { .columns = 40, .rows = 10 } };
    CHECK_EQ(runScript("more; echo $? > out", "", &terminal), "1\n");
    CHECK(terminal.output.find("usage") != std::string::npos);
    Terminal terminalWithoutSize;
    CHECK_EQ(runScript("more; echo $? > out", "", &terminalWithoutSize), "1\n");
    CHECK(terminalWithoutSize.output.find("usage") != std::string::npos);
}

TEST_CASE("shell: a script with a file or a pipe as its stdin passes it on to a command") {
    CHECK_EQ(runScript("echo one | sh -c 'cat' > out", ""), "one\n");
    CHECK_EQ(runScript("sh -c \"sh -c 'test.copy'\" < in > out", "one\r\ntwo"), "one\r\ntwo");
    CHECK_EQ(runScript("sh -c 'test.copy' < in > out; echo $? >> out", ""), "0\n");

    // Includes the characters of Ctrl+C and Enter
    std::string input;
    for (int i = 0; i < 5000; i++) {
        input += static_cast<char>(i % 251);
    }
    CHECK(runScript("sh -c 'test.slow' < in > out", input) == input);
}

TEST_CASE("shell: the end of a script's stdin doesn't end a command that reads something else") {
    CHECK_EQ(runScript("sh -c 'echo two | test.slow; echo $?' < in > out", ""), "two\n0\n");
    CHECK_EQ(runScript("sh -c 'cat in | test.slow | wc' < in > out", "1\n2\n"), "2 2 4\n");
}

TEST_CASE("shell: a script keeps the stdin that its commands don't read") {
    CHECK_EQ(runScript("sh -c 'while read l; do echo x | test.slow; test.idle; echo \"[$l]\"; done' < in > out", "1\n2\n3\n"), "x\n[1]\nx\n[2]\nx\n[3]\n");
    CHECK_EQ(runScript("sh -c 'read l; test.slow; test.copy; echo end' < in > out", "1\n2\n3\n"), "2\n3\nend\n");
}

TEST_CASE("shell: a script leaves the stdin that its commands don't read") {
    CHECK_EQ(runScript("{ sh -c 'test.wait100'; test.copy; } < in > out", "1\n2\n"), "1\n2\n");
    CHECK_EQ(runScript("while read l; do sh -c 'test.wait100'; echo \"[$l]\"; done < in > out", "1\n2\n3\n"), "[1]\n[2]\n[3]\n");
    CHECK_EQ(runScript("{ sh -c \"read l; sh -c 'test.wait100'\"; test.copy; } < in > out", "1\n2\n3\n"), "2\n3\n");
}

TEST_CASE("shell: a subshell restores the environment") {
    CHECK_EQ(runScript("export HOME=/a; sh -c '( export HOME=/changed ); sh -c \"echo \\$HOME\"' > out", ""), "/a\n");
    CHECK_EQ(runScript("unset BIN; BIN=/a; ( export BIN ); sh -c 'echo \"[$BIN]\"' > out", ""), "[]\n");
    CHECK_EQ(runScript("export BIN; ( : ); sh -c 'echo ${BIN-unset}' > out", ""), "unset\n");
    CHECK_EQ(runScript("export BIN=/a; ( unset BIN; ( export BIN=/b ); sh -c 'echo ${BIN-unset}' ) > out; sh -c 'echo $BIN' >> out; unset BIN", ""), "unset\n/a\n");
    setenv("SHELL_PIPE_TEST", "before", 1);
    runScript("( export SHELL_PIPE_TEST=changed )", "");
    CHECK_EQ(std::string(getenv("SHELL_PIPE_TEST")), "before");
    unsetenv("SHELL_PIPE_TEST");
}

TEST_CASE("shell: a command leaves the keys that it doesn't read") {
    Terminal terminal { .keys = "one two three four five\r" };
    const std::string line = "one two three four five\n";
    CHECK_EQ(runScript("test.wait100; read l; echo $l > out", "", &terminal), line);
    CHECK_EQ(runScript("test.wait100; test.wait100; read l; echo $l > out", "", &terminal), line);
    CHECK_EQ(runScript("test.wait100 < in; read l; echo $l > out", "data", &terminal), line);
    CHECK_EQ(runScript("sh -c 'test.wait100; test.wait100'; read l; echo $l > out", "", &terminal), line);
    CHECK_EQ(runScript("test.peek; read l; echo $l > out", "", &terminal), "ne two three four five\n");
    CHECK_EQ(runScript("test.wait100; { read l; echo $l; } < in > out", "data\n", &terminal), "data\n");
}

TEST_CASE("shell: a session runs lines that are pasted at once") {
    char temp[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(paths_get_temp_path(temp, sizeof(temp)), ERROR_NONE);
    Terminal terminal { .keys = "cd " + std::string(temp) + "\rtest.wait100\rtest.wait100 < in\rwhile read l; do test.wait100; echo $l; done < in > out\rexit\rrest\r" };
    CHECK_EQ(runScript("shell; read l; echo $l >> out", "1\n2\n", &terminal), "1\n2\nrest\n");
}

TEST_CASE("shell: closing the terminal ends a command in a script with redirected stdin") {
    Terminal terminal { .size = { .columns = 40, .rows = 10 }, .openMillis = 300 };
    runScript("sh -c 'test.wait; test.wait' < in", "1\n", &terminal);
    runScript("sh -c 'echo 1 | test.wait'", "", &terminal);
}

TEST_CASE("shell: Ctrl+C ends a script") {
    Terminal terminal { .typeMillis = 100, .keys = "\x03" };
    CHECK_EQ(runScript("echo start > out; while :; do :; done; echo end >> out", "", &terminal), "start\n");
    CHECK_EQ(runScript("echo start > out; while :; do test.wait; done; echo end >> out", "", &terminal), "start\n");
    CHECK_EQ(runScript("echo start > out; while :; do test.idle; done; echo end >> out", "", &terminal), "start\n");
    CHECK_EQ(runScript("echo start > out; read l; echo end >> out", "", &terminal), "start\n");
    CHECK_EQ(runScript("echo start > out; sh -c 'while :; do :; done'; echo end >> out", "", &terminal), "start\n");
    CHECK_EQ(runScript("echo start > out; sh -c 'while :; do test.wait; done'; echo end >> out", "", &terminal), "start\n");
    CHECK_EQ(runScript("echo start > out; while :; do :; done < in; echo end >> out", "1\n", &terminal), "start\n");
}

TEST_CASE("shell: Ctrl+C returns to the prompt of a session") {
    char temp[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(paths_get_temp_path(temp, sizeof(temp)), ERROR_NONE);
    const std::string cd = "cd " + std::string(temp) + "\r";
    Terminal builtins { .keys = cd + "f() { while :; do :; done; }; f; echo no > out\r\x03" "echo $? > out\rexit\r" };
    CHECK_EQ(runScript("shell", "", &builtins), "130\n");
    Terminal command { .keys = cd + "sh -c 'while :; do test.wait; done'; echo no > out\r\x03" "echo $? > out\rexit\r" };
    CHECK_EQ(runScript("shell", "", &command), "130\n");
}

TEST_CASE("shell: keys that are typed while a script only runs builtins aren't lost") {
    Terminal terminal { .keys = "one\r" };
    CHECK_EQ(runScript("i=0; while [ $i -lt 20000 ]; do i=$((i+1)); done; read l; echo $l > out", "", &terminal), "one\n");
}

TEST_CASE("shell: a script ends when its terminal is closed or it gets a signal") {
    const std::string scripts[] = {
        "while :; do :; done",
        "while :; do test.wait; done",
        "while :; do test.idle; done",
        "sh -c 'while :; do :; done'; while :; do :; done",
        "sh -c 'while :; do test.wait; done'; while :; do test.wait; done",
    };
    for (const auto& script : scripts) {
        for (const int sig : { 0, SIGHUP, SIGINT, SIGTERM }) {
            CAPTURE(script);
            CAPTURE(sig);
            Terminal terminal { .size = { .columns = 40, .rows = 10 }, .openMillis = 200, .signal = sig };
            CHECK_EQ(runScript("echo start > out; " + script + "; echo end >> out", "", &terminal), "start\n");
        }
    }
}

TEST_CASE("shell: a command that ignores the end of its terminal ends when its shell is stopped") {
    for (const std::string script : { "test.stay", "sh -c test.stay" }) {
        CAPTURE(script);
        Terminal terminal { .size = { .columns = 40, .rows = 10 }, .openMillis = 200, .signal = SIGHUP, .nextSignal = SIGTERM };
        CHECK_EQ(runScript("echo start > out; " + script + "; echo end >> out", "", &terminal), "start\n");
    }
}

TEST_CASE("shell: a session that a signal ends returns the status of the signal") {
    Terminal terminal { .keys = "test.hangup\r" };
    CHECK_EQ(runScript("shell; echo $? > out", "", &terminal), "129\n");
}

TEST_CASE("shell: a script without stdin runs until its end") {
    Terminal terminal { .isOpen = false };
    CHECK_EQ(runScript("{ echo start; test.wait100; echo $?; cat < in; sh -c 'test.wait100; echo child'; test.copy; read l; echo $?; } > out", "data\n", &terminal), "start\n0\ndata\nchild\n1\n");
    Terminal endless { .openMillis = 200, .signal = SIGTERM, .isOpen = false };
    CHECK_EQ(runScript("echo start > out; while :; do :; done; echo end >> out", "", &endless), "start\n");
}

TEST_CASE("shell: more only waits for a key when the script uses the terminal for both its output and its keys") {
    std::string lines;
    for (int i = 0; i < 40; i++) {
        lines += "line\n";
    }
    const AppWindowSize size { .columns = 40, .rows = 10 };

    Terminal outputFile { .size = size };
    CHECK_EQ(runScript("sh -c 'more in' > out", lines, &outputFile), lines);
    Terminal inputFile { .size = size };
    runScript("sh -c 'more in' < in", lines, &inputFile);
    CHECK_EQ(inputFile.output, lines);
    Terminal duplicated { .size = size };
    CHECK_EQ(runScript("sh -c 'more in 1>&2' 2> out", lines, &duplicated), lines);
    Terminal capture { .size = size };
    CHECK_EQ(runScript("x=$(sh -c 'more in'); echo \"$x\" > out", lines, &capture), lines);

    Terminal paged { .size = size, .openMillis = 300 };
    runScript("sh -c 'more in'", lines, &paged);
    CHECK(paged.output.find("--More--") != std::string::npos);
    Terminal piped { .size = size, .openMillis = 300 };
    runScript("sh -c 'cat in | more'", lines, &piped);
    CHECK(piped.output.find("--More--") != std::string::npos);
}

TEST_CASE("shell: feof() reports the end of an app's stdin") {
    CHECK_EQ(runScript("test.end < in > out", "0123456789abc"), "13 1 0 0\n");
}

TEST_CASE("shell: the home directory is not shared through the environment of the process") {
    const char* home = getenv("HOME");
    const std::string before = home != nullptr ? home : "";
    CHECK_EQ(runScript("export HOME=/somewhere; sh -c 'echo $HOME' > out", ""), "/somewhere\n");
    CHECK_EQ(runScript("HOME=/elsewhere sh -c 'echo $HOME' > out", ""), "/elsewhere\n");
    CHECK_EQ(runScript("export HOME=/somewhere; ( HOME=/changed ); sh -c 'echo $HOME' > out", ""), "/somewhere\n");
    CHECK_EQ(runScript("unset HOME; ( export HOME=/changed ); sh -c 'echo \"[$HOME]\"' > out", ""), "[]\n");
    CHECK_EQ(runScript("export HOME=/somewhere; unset HOME; sh -c 'echo \"[$HOME]\"' > out", ""), "[]\n");
    CHECK_EQ(runScript("export BIN=/bin; sh -c 'echo $BIN' > out; unset BIN", ""), "/bin\n");
    home = getenv("HOME");
    CHECK_EQ(before, home != nullptr ? home : "");
}
