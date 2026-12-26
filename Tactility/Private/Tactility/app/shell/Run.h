#pragma once

/**
 * Runs a script file in the current interpreter state.
 *
 * Positional parameters are set from argv for the duration and restored afterwards, so `$1` inside
 * the script refers to the script's own arguments rather than the shell's.
 */
int runScript(const char* resolvedPath, int argc, char** argv);

/**
 * Loads and runs an ELF binary as its own app instance (app_execute_for_result_with_streams(),
 * app/execute.h): its own task, stack and fd table, loaded and relocated against the firmware's
 * symbol table by app-module's own AppLoaderApi for APP_LOCATION_PATH. Its stdio is piped through
 * three AppStreams this app owns and pumps, the same way a real shell's parent process pipes a
 * child's stdio; that is why plain printf()/read() work in these binaries unmodified.
 */
int runElf(const char* resolvedPath, int argc, char** argv);

/**
 * Runs an installed app's binary like runElf(), but started from its registered manifest @a id,
 * so it gets the stack and memory configuration that manifest declares.
 */
int runInstalled(const char* id, const char* resolvedPath, int argc, char** argv);

/**
 * Runs a registered, in-memory app (APP_LOCATION_MEMORY) as its own app instance, the same way
 * runElf() runs a loaded binary as one: its own task and fd table, stdio piped through this app's
 * own. Used for shell commands resolved via Shell::forEachCommand() instead of calling their
 * AppMainFn inline on the shell's own task.
 */
int runFromMemory(const char* id, int argc, char** argv);

/** Whether the shell that started this one redirected its stdin. Only known once stdin is readable, see app_io_set_cr_translation(). */
bool isOwnInputData();

/**
 * Takes the oldest key that was typed while a command ran and that the command didn't read.
 * Whatever reads the shell's own stdin must use these keys first.
 * @return -1 without such a key
 */
int takeUnreadKey();

/**
 * Deletes the temporary file with the shell's own stdin, if a command needed one, and leaves the input that wasn't read
 * to the shell that started this one. Call it on the shell's thread when the shell ends.
 */
void releaseStoredInput();

/** Makes signals end the script that runs on this thread, instead of the app. Call it on the shell's thread when the shell starts. */
void installSignalHandlers();

/**
 * Ends the script that runs on this thread before its next step.
 * @param[in] sig the signal that the script ends for. Ctrl+C is SIGINT.
 */
void interruptScript(int sig);

/** Lets the next line of a session run after Ctrl+C. Other signals end the session. */
void clearCtrlC();

/** Whether this thread's shell got a signal that ends it, or its terminal was closed */
bool isShellEnding();

void endLineIfNeeded();
