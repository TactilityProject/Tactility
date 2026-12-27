#pragma once

#include <tactility/device.h>

namespace tt::settings::power {

/** Persists the current supported power controls of a power supply device. */
bool saveDevice(struct Device* device);

/** Applies saved power controls to every power supply device that supports them. */
void applyAll();

} // namespace tt::settings::power
