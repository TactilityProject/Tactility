#pragma once

#include_next "tusb_config.h"

// esp_tinyusb sizes the MIDI buffers for a full-speed port.
// A bulk endpoint of a high-speed port is 512 bytes, and TinyUSB refuses the configuration when the buffers are smaller.
#if (CFG_TUD_MAX_SPEED == OPT_MODE_HIGH_SPEED)
#undef CFG_TUD_MIDI_EP_BUFSIZE
#undef CFG_TUD_MIDI_RX_BUFSIZE
#undef CFG_TUD_MIDI_TX_BUFSIZE
#define CFG_TUD_MIDI_EP_BUFSIZE 512
#define CFG_TUD_MIDI_RX_BUFSIZE 512
#define CFG_TUD_MIDI_TX_BUFSIZE 512
#endif
