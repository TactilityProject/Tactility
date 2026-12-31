#pragma once

#include <tactility/device.h>

namespace tt::settings::power {

/** Persists the chosen quick-charge state of a power supply device. */
bool saveQuickChargeEnabled(struct Device* device, bool enabled);

/** Persists the chosen power-output state of a power supply device. */
bool savePowerOutputEnabled(struct Device* device, bool enabled);

/** Applies saved quick-charge settings to every supporting device. Charging itself is not persisted so it is re-enabled after a reboot. */
void applyQuickCharge();

/** @return true when a device has a saved power-output state that differs from its current state. */
bool hasPowerOutputChange();

/** Applies saved power-output settings to every supporting device. Suspend the USB host first when hasPowerOutputChange() is true. */
void applyPowerOutput();

} // namespace tt::settings::power
