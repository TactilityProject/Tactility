#pragma once

#include <tactility/device.h>

/** @return true if the device was successfully constructed, added and started. */
bool cl32_v3_create_keyboard(struct Device* i2c0);

error_t cl32_v3_destroy_keyboard();
