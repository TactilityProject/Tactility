# LR11x0 driver module

Kernel driver for the Semtech LR1110 sub-GHz LoRa and (G)FSK transceiver, built on
[RadioLib](https://github.com/jgromes/RadioLib). It registers a `radio` device
(see `<tactility/drivers/radio.h>`) that supports LoRa and FSK for TX and RX.
The GNSS and Wi-Fi scanners of the chip are not used.

The device is a child of an SPI controller. The chip-select line comes from the parent's
`cs-gpios` entry matching the node's unit address; the `reg` property must match that
unit address (checked at device start). The chip-select, reset, busy and IRQ (DIO9) lines
must be SoC GPIOs (the RadioLib HAL drives them directly). The optional enable line can live on any
GPIO controller, including IO expanders.

Example (Elecrow ThinkNode M9):

```dts
spi0 {
    compatible = "espressif,esp32-spi";
    cs-gpios = <&gpio0 16 GPIO_FLAG_NONE>, // 0: Display
               <&gpio0 48 GPIO_FLAG_NONE>, // 1: SD card
               <&gpio0 39 GPIO_FLAG_NONE>; // 2: LoRa radio (LR1110)
    /* ... */

    radio@2 {
        compatible = "semtech,lr1110";
        reg = <2>;
        pin-reset = <&gpio0 45 GPIO_FLAG_NONE>;
        pin-busy = <&gpio0 41 GPIO_FLAG_NONE>;
        pin-irq = <&gpio0 42 GPIO_FLAG_NONE>;
        tcxo-millivolts = <3300>;
        // DIO5 and DIO6 drive the RF switch
        rf-switch-dios = <0x03>;
        rf-switch-standby = <0x00>;
        rf-switch-rx = <0x01>;
        rf-switch-tx = <0x03>;
        rf-switch-tx-hp = <0x02>;
    };
};
```

Notes:

- The RF switch properties are bitmasks of the DIOs: bit 0 DIO5, bit 1 DIO6, bit 2 DIO7, bit 3 DIO8, bit 4 DIO10.
  `rf-switch-dios` selects the DIOs that drive the switch, the other properties give their levels per mode.
- Output power above 14 dBm uses the high power PA, which uses the `rf-switch-tx-hp` levels.
- The radio engine follows the SX126x driver: one radio thread, duty-cycled RX, TX-done waits derived from the
  time-on-air, listen-before-talk (`RADIO_PARAMETER_LBT`) and requests served without leaving RX.
- `RADIO_PARAMETER_CURRENT_LIMIT` isn't supported: RadioLib doesn't configure the over-current protection of the LR11x0.
- Hotplug: before the device starts, the probe powers and resets the module and reads the chip type with the
  GetVersion command. While the radio is on, the radio thread does that.
- Chips with transceiver firmware 0x0303 can't receive LoRa at 500 kHz bandwidth. The firmware version is logged when
  the modem starts. Updating it isn't supported yet.

## Roadmap / not yet implemented

- LR-FHSS transmission.
- LR1120 and LR1121 (2.4 GHz band).
