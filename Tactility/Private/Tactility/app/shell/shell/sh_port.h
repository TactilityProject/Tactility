// Platform interface for the shell core. The device and host builds provide
// their own implementation (sh_port_esp.c / sh_port_host.c). This is the only
// seam between the pure-C core and the outside world.
#pragma once

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Run an external (non-builtin) command with a fully-expanded argv.
// Returns the command's exit status. Sets *found to 1 if the command existed,
// 0 if it could not be located (so the core can report "not found").
int sh_port_run_external(int argc, char **argv, int *found);

// Ordered fd-level redirection over fds 0/1/2 (stdin/stdout/stderr). Each item
// points a source fd at a file, at another fd's current target (dup), or at a
// discard sink (close). Applied left to right so `>f 2>&1` and `2>&1 >f`
// differ. Only fds 0/1/2 are supported — a source fd outside that range fails.
typedef enum {
    SH_RD_IN,      // fd < path
    SH_RD_OUT,     // fd > path  (truncate)
    SH_RD_APPEND,  // fd >> path
    SH_RD_DUP,     // fd >& dupfd
    SH_RD_CLOSE,   // fd >&-
} sh_rd_op;

typedef struct {
    int         fd;    // source fd (0/1/2)
    sh_rd_op    op;
    const char *path;  // IN/OUT/APPEND target
    int         dupfd; // DUP target fd
} sh_redir_rt;

typedef struct {
    FILE *orig[3];      // original stdin/stdout/stderr
    int   touched[3];   // which streams were reassigned
    FILE *opened[8];    // files we opened and must close on restore
    int   nopened;
} sh_redir_saved;

// Apply the ordered list; save originals into *saved. Returns 0 on success, -1
// on failure (partial work is unwound; restore must NOT be called after -1).
int  sh_redir_apply(const sh_redir_rt *items, int n, sh_redir_saved *saved);
void sh_redir_restore(sh_redir_saved *saved);

// The exit status (128 + signal number) with which the running script must end, or 0 to continue.
// The core calls this between all steps of a script, so it must be cheap.
int sh_port_interrupt_status(void);

// Fill buf with a scratch temp-file path used for temp-file pipe semantics (pipelines,
// here-docs, command substitution). Each call must return a path distinct from every other
// currently-live one; `which` is a caller-computed hint only and callers may pick overlapping
// values, so an implementation that echoes `which` straight into the filename risks collisions
// between unrelated call sites - the caller never relies on `which` producing the same path
// again, so a purely internal counter is a valid, safer implementation.
void sh_port_tmpfile(int which, char *buf, int bufsz);

// Working directory (cd / pwd builtins).
int  sh_port_chdir(const char *path);       // 0 on success
void sh_port_getcwd(char *buf, int bufsz);

// The environment for the commands that the shell runs, like getenv(), setenv() with overwriting, and unsetenv().
const char *sh_port_getenv(const char *name);
void sh_port_setenv(const char *name, const char *value);
void sh_port_unsetenv(const char *name);

#ifdef __cplusplus
}
#endif
