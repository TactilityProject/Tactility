// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct MockRadioConfig {
    int _unused;
};

struct Device;

/**
 * Makes transmissions of the radio take @a delay_ms, like a radio that listens before it talks. While one is ongoing,
 * the next transmission is refused. 0 sends them right away.
 */
void mock_radio_set_tx_delay(struct Device* device, uint32_t delay_ms);

/** Reports RADIO_TRANSMISSION_STATE_CHANNEL_BUSY for the transmissions of the next @a duration_ms, like a radio that receives a packet */
void mock_radio_set_busy_for(struct Device* device, uint32_t duration_ms);

/** Reports RADIO_TRANSMISSION_STATE_TIMEOUT for the next @a count transmissions, although they are sent, like a radio that misses an interrupt */
void mock_radio_set_tx_timeouts(struct Device* device, uint32_t count);

/** Sets the SNR in dB that the radio reports for the packets it receives */
void mock_radio_set_rx_snr(struct Device* device, float snr);

#ifdef __cplusplus
}
#endif
