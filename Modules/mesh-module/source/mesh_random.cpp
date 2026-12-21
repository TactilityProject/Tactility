// SPDX-License-Identifier: Apache-2.0
// Tests link their own mesh_random(), so this file must not define anything else.
#include <mesh/random.h>

#ifdef ESP_PLATFORM
#include <esp_random.h>
#else
#include <cstdint>
#include <random>
#endif

extern "C" void mesh_random(void* buffer, size_t length) {
#ifdef ESP_PLATFORM
    esp_fill_random(buffer, length);
#else
    std::random_device device;
    auto* bytes = static_cast<uint8_t*>(buffer);
    for (size_t i = 0; i < length; i++) {
        bytes[i] = static_cast<uint8_t>(device());
    }
#endif
}
