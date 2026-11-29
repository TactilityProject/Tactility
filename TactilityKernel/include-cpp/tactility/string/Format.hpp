// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdarg>
#include <cstdio>
#include <string>

namespace tt::string {

/**
 * Formats like snprintf(), e.g. format("%s/app/%s", root, id), and returns the result.
 * Use it instead of std::format() and std::stringstream: those link the locale, stream and floating point formatting code of
 * libstdc++, which takes about 200 KiB of the firmware. The build fails when that code is linked, see
 * Buildscripts/check-libstdcxx.py.
 */
[[gnu::format(printf, 1, 2)]] inline ::std::string format(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    va_list copy;
    va_copy(copy, arguments);
    const int length = vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    ::std::string result;
    if (length > 0) {
        result.resize(static_cast<size_t>(length));
        vsnprintf(result.data(), static_cast<size_t>(length) + 1, format, arguments);
    }
    va_end(arguments);
    return result;
}

}
