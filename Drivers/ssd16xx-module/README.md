# SSD16xx e-paper

A driver for black and white e-paper panels with a Solomon Systech `SSD1680`/`SSD1685` family
controller, driven over SPI. Supported panel: `gdey029t71h` (Good Display, 2.9", 168x384,
SSD1685), used by the CL-32.

The display reports `DISPLAY_COLOR_FORMAT_MONOCHROME` (ADR 0029). `draw_bitmap()` copies the
pixels into a 1 bit target buffer in panel orientation and returns. A task sends the target to the
panel, so drawing never waits for the panel. Draws that arrive within 30 ms share one update.

## Refresh modes

The `refresh-mode` property selects how changed pixels are driven.

### `partial` (default)

The controller holds two images, the old one (`0x26`) and the new one (`0x24`). A partial update
writes the new image and runs the panel's own partial waveform from OTP, which drives the pixels
that differ. The analog supplies stay on between updates and are switched off after 3 seconds
without updates. On the GDEY029T71H an update keeps the panel busy for about 410 ms.

### `pulse` (experimental)

The two RAM planes hold drive masks instead of images, and a short waveform that the driver writes
to controller RAM (`0x32`) drives each changed pixel with a few pulses:

- **Masks.** Each pixel is held (`0x26`=1, `0x24`=0), driven white (0, 1) or driven black (0, 0).
  Held pixels get VSS, so only pixels that change are driven.
- **Per pixel budget.** A pixel that changes gets 3 pulses towards its new colour. After each pulse
  the remaining count goes down, and at 0 the pixel is held. A pixel that changes again during its
  pulses gets a new budget in the new direction. New draws are picked up between pulses, so updates
  overlap instead of waiting for each other.
- **Short waveform.** One group of 10 frames at the drive voltage and 1 frame at VSS. Each pulse
  keeps the panel busy for about 107 ms. The masks are only sent again when they change, and the
  analog supplies stay on between pulses (`0x22` = `0x04` instead of `0xC4`).
- **Cleanup.** Pulses build up ghosting. After 256 changed images, or 192 pulses on one pixel, the
  next idle moment does a full refresh with the panel's own waveform, which resets the controller
  out of the RAM waveform first. Full refreshes also happen at the first draw, after sleep, after
  a failed transfer and when requested.

The pulse waveform has no temperature compensation, so contrast can drop in the cold.

## Credits

Pulse mode is a port of the SSD1685 driver of [SolarOS](https://github.com/nilseuropa/solar_os)
by nilseuropa (Apache-2.0): the drive masks, the per pixel budget, the cleanup policy and the
register settings of the RAM waveform. The waveform construction was adapted by SolarOS from
[Fastwave-Eink-Driver](https://github.com/bootdsc/Fastwave-Eink-Driver) by Bootdsc (Apache-2.0,
Copyright 2026 Bootdsc).

Register reference: Solomon Systech SSD1685 datasheet, commands `0x0C`, `0x21`, `0x22`, `0x32`,
`0x37` and `0x3F`.

License: [Apache v2.0](LICENSE-Apache-2.0.md)
