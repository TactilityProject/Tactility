// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>

#include <cstdio>

extern "C" {

/** Called when this binary is loaded as a library, like the system libraries that an app uses */
int pid_fixture_getpid() {
    // No tail call, as getpid() looks at its return address
    volatile int pid = getpid();
    return pid;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        return 1;
    }
    FILE* file = fopen(argv[1], "w");
    if (file == nullptr) {
        return 1;
    }
    fprintf(file, "%d", static_cast<int>(getpid()));
    fclose(file);
    return 0;
}

}
