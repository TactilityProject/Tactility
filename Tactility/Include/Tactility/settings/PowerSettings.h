#pragma once

#include <tactility/device.h>

namespace tt::settings::power {

/** Persists the chosen charging state of a power supply device. */
bool saveChargeEnabled(struct Device* device, bool enabled);

/** Persists the chosen quick-charge state of a power supply device. */
bool saveQuickChargeEnabled(struct Device* device, bool enabled);

/** Persists the chosen power-output state of a power supply device. */
bool savePowerOutputEnabled(struct Device* device, bool enabled);

/** Applies saved charging and quick-charge settings to every supporting device. */
void applyCharging();

/** @return true when a device has a saved power-output state that differs from its current state. */
bool hasPowerOutputChange();

/** Applies saved power-output settings to every supporting device. Suspend the USB host first when hasPowerOutputChange() is true. */
void applyPowerOutput();

} // namespace tt::settings::power
