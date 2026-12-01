// The static libstdc++ of the compiler was built against glibc 2.38 or newer, which redirects strto* calls to the
// C23 variants. glibc 2.36 of the target doesn't have them. The only difference is the parsing of binary numbers (0b).
#include <stdlib.h>

unsigned long __isoc23_strtoul(const char* string, char** end, int base) {
    return strtoul(string, end, base);
}

long __isoc23_strtol(const char* string, char** end, int base) {
    return strtol(string, end, base);
}

unsigned long long __isoc23_strtoull(const char* string, char** end, int base) {
    return strtoull(string, end, base);
}

long long __isoc23_strtoll(const char* string, char** end, int base) {
    return strtoll(string, end, base);
}
