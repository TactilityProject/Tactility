// SPDX-License-Identifier: Apache-2.0
#include <cstdint>

static int runs = 0;

// Returns how often it ran with these global variables
extern "C" int32_t main(int, char*[]) {
    return ++runs;
}
