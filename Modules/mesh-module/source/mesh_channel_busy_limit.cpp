// SPDX-License-Identifier: Apache-2.0
// Tests link their own mesh_host_get_channel_busy_limit_ms(), so this file must not define anything else.
#include <mesh/backend.h>
#include <mesh/mesh_airtime.h>

extern "C" uint32_t mesh_host_get_channel_busy_limit_ms(MeshHost* host) {
    MeshRadioProfile profile;
    mesh_host_get_radio_profile(host, &profile);
    return mesh_airtime_channel_busy_limit_ms(profile);
}
