// The standard streams of the shell that runs on the calling thread. The C library can have a single stdout for the
// whole process (e.g. glibc), so redirecting that one would also redirect the output of other apps.
//
// Include this last in every source file of the shell that reads or prints.
#pragma once

#ifdef __cplusplus
#include <cstdio>
extern "C" {
#else
#include <stdio.h>
#endif

// The stream of fd 0, 1 or 2. Assign to it to redirect it. NULL for any other fd.
FILE **sh_stream(int fd);

// The fd of the app (0, 1 or 2) that the stream of @a fd leads to, or -1 when it's redirected to a file.
// Unlike fileno(), it doesn't need the lock of the stream, which another app can hold while it waits.
int sh_stream_fd(int fd);

#ifdef __cplusplus
}
#endif

#undef stdin
#undef stdout
#undef stderr
#define stdin (*sh_stream(0))
#define stdout (*sh_stream(1))
#define stderr (*sh_stream(2))

// These use the stream of the C library
#undef printf
#undef puts
#undef putchar
#define printf(...) fprintf(stdout, __VA_ARGS__)
#define puts(text) fprintf(stdout, "%s\n", text)
#define putchar(character) fputc(character, stdout)
