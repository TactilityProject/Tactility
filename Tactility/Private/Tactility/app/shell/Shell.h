#pragma once

#include <cstddef>

extern "C" {
#include <Tactility/app/shell/shell/sh.h>
}

/**
 * Command registry and dispatcher.
 *
 * Replaces `esp_console`, which is not exported to ELF apps. Only six of its entry points were
 * used upstream (init, run, cmd_register, get_completion, get_hint, register_help_command), so a
 * small table plus an argv splitter covers the same ground without needing the component.
 */
namespace Shell {

struct Command {
    const char* name;
    const char* help;
    /** The app manifest this command starts. Equals name for a built-in app. */
    const char* id;
    /** Binary to run for an installed app, nullptr for a built-in one. */
    const char* path;
};

/**
 * Prepares the working directory and the state of a session: its variables, functions, positional parameters and $?.
 * Every shell has its own state, because several can run at the same time.
 * @param[out] interpreter release it with sh_state_free()
 */
void init(sh_state& interpreter);

/** Runs `line` through the shell interpreter: expansion, redirection, pipelines and control flow. */
void execute(sh_state& interpreter, const char* line);

/**
 * Looks up and runs a single builtin with an already-expanded argv.
 *
 * Called by the interpreter (via sh_port_run_external) once it has finished expanding a command
 * line, so this sees the final arguments with globs, variables and quotes already resolved.
 *
 * @param[out] found 1 if a command of that name exists, 0 otherwise
 * @return the command's exit status, or 127 when not found
 */
int runCommand(int argc, char** argv, int* found);

/**
 * Runs script text with `argv` installed as $0..$N for its duration.
 * @return the script's exit status
 */
int runScriptSource(const char* source, int argc, char** argv);

/** Calls `callback` for each registered command, for `help` and tab completion. */
void forEachCommand(void* context, void (*callback)(const Command& command, void* context));

/**
 * Completes the final word of `line`.
 *
 * Every word completes against filesystem paths, and a first word without a '/' against command
 * names as well. That is why this lives here rather than in LineEditor: it needs both the command
 * table and ShellFs.
 *
 * On a unique match, `outSuffix` receives the text to append. On several, the common prefix shared
 * by all of them is returned instead (which may be empty), and the candidates are printed.
 *
 * @param[out] outSuffix text to append to the line
 * @param[out] outListed true if candidates were printed, so the caller knows to redraw the prompt
 * @return true if there was anything to complete
 */
bool complete(const char* line, char* outSuffix, size_t suffixSize, bool* outListed);

void writeRaw(const void* data, size_t length);

} // namespace Shell
