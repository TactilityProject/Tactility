// Replaces the limit of mesh-module, which is at least 4 seconds, to keep the tests short.
// The real limit has its own test in airtime_test.cpp.
#include <mesh/backend.h>

extern "C" uint32_t mesh_host_get_channel_busy_limit_ms(MeshHost*) { return 1000; }
