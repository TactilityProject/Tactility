#pragma once

#include <tactility/error.h>

error_t cl32_v4_display_detect_start();
void cl32_v4_display_detect_stop();

/** Stops, removes and destructs the detected display device. */
error_t cl32_v4_display_teardown();
