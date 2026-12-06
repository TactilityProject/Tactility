# PWM Buzzer Driver

A driver for a passive buzzer driven by a `PWM_TYPE` device. It exposes the generic
`BUZZER_TYPE` API, so apps and board code can start a sequence with `buzzer_play()`,
cancel it with `buzzer_stop()` and query it with `buzzer_is_playing()`.

`buzzer_play()` copies the notes and returns immediately; the driver plays them on its own
task. Calling it again while a sequence is playing returns `ERROR_BUSY`. The notes copy
prefers PSRAM when it is available.

Example devicetree:

```dts
buzzer {
    compatible = "pwm-buzzer";
    pwm = <&buzzer_pwm>;
};
```

License: [Apache v2.0](LICENSE-Apache-2.0.md)
