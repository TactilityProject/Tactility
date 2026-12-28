# OV02C10 MIPI CSI Camera Driver

A driver for the `OV02C10` 2MP MIPI CSI camera sensor by OmniVision. It outputs 1280x720 at 30 fps.

The sensor needs a 24 MHz clock. The driver expects that the camera module has its own oscillator.

- ESP Video Components: https://github.com/espressif/esp-video-components
- The register settings (`source/ov02c10_registers.h`) and the image tuning (`config/ov02c10.json`) are from the `esp_cam_sensor` component by Espressif, in the [JC1060P470C-I-W-Y examples](http://pan.jczn1688.com/directlink/1/HMI%20display/JC1060P470C_I_W_Y.zip) by Guition (Apache v2.0)

License: [Apache v2.0](LICENSE-Apache-2.0.md)
