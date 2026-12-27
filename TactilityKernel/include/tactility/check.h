#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <tactility/log.h>

__attribute__((noreturn)) extern void __crash(void);

/** Logs which check failed and crashes. The crash report has it too. Called by check(). */
__attribute__((noreturn)) extern void __check_failed(const char* message, const char* file, int line);

#define CHECK_GET_MACRO(_1, _2, NAME, ...) NAME
#define check(...) CHECK_GET_MACRO(__VA_ARGS__, CHECK_MSG, CHECK_NO_MSG)(__VA_ARGS__)

#define CHECK_NO_MSG(condition) \
    do { \
        if (!(condition)) { \
            __check_failed(#condition, __FILE__, __LINE__); \
        } \
    } while (0)

#define CHECK_MSG(condition, message) \
    do { \
        if (!(condition)) { \
            __check_failed(message, __FILE__, __LINE__); \
        } \
    } while (0)

#ifdef __cplusplus
}
#endif
