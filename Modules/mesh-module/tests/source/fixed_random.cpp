// Replaces mesh_random() of mesh-module with a fixed sequence, so every run of the tests is the same.
// The tests of the mesh backends use this file too.
#include <mesh/random.h>

#include <cstdint>
#include <mutex>
#include <random>

extern "C" void mesh_random(void* buffer, size_t length) {
    static std::mutex mutex;
    // Differs from the seed of the other node in the MeshCore tests, as the same seed gives both nodes the same key
    static std::mt19937 generator { 1 };
    const std::lock_guard lock(mutex);
    auto* bytes = static_cast<uint8_t*>(buffer);
    for (size_t i = 0; i < length; i++) {
        bytes[i] = static_cast<uint8_t>(generator());
    }
}
