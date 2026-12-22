#pragma once

#include <tactility/error.h>

enum class Cl32HardwareRevision {
    Unknown,
    Revision2,
    Revision3,
};

Cl32HardwareRevision cl32_hardware_revision();

error_t cl32_power_detect_start();
void cl32_power_detect_stop();

/** Stops, removes and destructs the devices for the relevant hardware revision. */
error_t cl32_teardown_devices();
