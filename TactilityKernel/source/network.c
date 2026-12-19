// SPDX-License-Identifier: Apache-2.0
#include <tactility/network.h>

#include <tactility/device.h>
#include <tactility/drivers/wifi.h>

#include <stdatomic.h>
#include <stddef.h>

static _Atomic(NetworkHostCheck) host_check = NULL;

static bool check_wifi_connected(struct Device* device, void* context) {
    if (!device_is_ready(device)) {
        return true;
    }
    enum WifiStationState state = WIFI_STATION_STATE_DISCONNECTED;
    if (wifi_get_station_state(device, &state) == ERROR_NONE && state == WIFI_STATION_STATE_CONNECTED) {
        *(bool*)context = true;
        return false;
    }
    return true;
}

bool network_is_available(void) {
    bool available = false;
    device_for_each_of_type(&WIFI_TYPE, &available, check_wifi_connected);
    if (available) {
        return true;
    }
    const NetworkHostCheck host = atomic_load(&host_check);
    return host != NULL && host();
}

void network_set_host_check(NetworkHostCheck host) {
    atomic_store(&host_check, host);
}
