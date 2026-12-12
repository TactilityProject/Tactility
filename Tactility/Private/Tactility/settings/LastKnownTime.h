#pragma once

namespace tt::settings {

/**
 * Restores the last known time when the clock is behind it, as time doesn't go backwards.
 * Then keeps it up to date whenever the system time changes.
 */
void initLastKnownTime();

}
