// SPDX-License-Identifier: Apache-2.0
// The parts of Arduino's Stream that the MeshCore library uses. The backend doesn't use streams.
#pragma once

#include <cstddef>
#include <cstdint>

class Stream {
public:
    virtual ~Stream() = default;
    virtual size_t write(const uint8_t*, size_t) { return 0; }
    virtual size_t readBytes(uint8_t*, size_t) { return 0; }
    void print(char) {}
    void print(const char*) {}
    void println() {}
};
