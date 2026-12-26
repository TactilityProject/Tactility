# 0031. Ctrl+C follows the ISIG flag of the app

- Status: Proposed
- Date: 2026-12-14

## Context

Apps get POSIX signals through `app_signal_send()`, `kill()` and `signal()` (`app-module`), but the shell passed Ctrl+C to the app that it runs as the character `0x03`. Commands that stop on `SIGINT`, such as `log`, couldn't be stopped with Ctrl+C, while editors and games read Ctrl+C as a key.

Tactility has no tty driver and no process groups. The shell reads the keys of the Terminal app and writes them to the stdin stream of the app that it runs, so it is the only place that can turn a key into a signal.

Alternatives considered:

- Always send `SIGINT`. Editors that use Ctrl+C as a key, like Neatvi, would end.
- Never send `SIGINT`, and let apps look for `0x03` themselves. Every command would need its own key handling, and ported code that expects `SIGINT` wouldn't work.
- Turn the character into a signal when the app reads its stdin. A busy app that doesn't read wouldn't be interrupted.

## Decision

Ctrl+C follows the `ISIG` flag of `c_lflag`, as on a POSIX terminal. Each app instance has its own termios flags, set with `tcsetattr()` on its stdin. `ISIG` is set by default.

A program that runs another app and forwards its keys (the shell) sends `SIGINT` for Ctrl+C when `app_signal_is_isig_set()` is true for that app, and drops the character. Otherwise it writes `0x03` to the app's stdin.

Apps that read Ctrl+C as a key clear `ISIG`, like they do on Linux (e.g. with `cfmakeraw()`). An interactive shell clears its own `ISIG`, so a shell that runs it doesn't end it.

`raise(sig)` is `kill(getpid(), sig)`: it signals the calling app instance, never the process or the device.

## Consequences

- Ported terminal programs work unchanged: BusyBox vi keeps `ISIG` and handles `SIGINT`, Neatvi and Doom clear it.
- An app without a `SIGINT` handler that keeps `ISIG` ends with status 130 on Ctrl+C.
- Ctrl+C also ends the script that runs the app, with status 130, unless the app read keys after it. An interactive shell returns to its prompt.
- Without process groups only the app that the shell runs gets `SIGINT`. Apps that it started in turn don't, unless it's a shell script: `sh` passes the signal on.
- Other key signals (`SIGQUIT` for Ctrl+\, `SIGTSTP` for Ctrl+Z) aren't generated.
