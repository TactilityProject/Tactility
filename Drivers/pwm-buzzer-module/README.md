# PWM Buzzer Driver

A driver for a passive buzzer driven by a `PWM_TYPE` device. It exposes the generic
`BUZZER_TYPE` API, so apps and board code can play a sequence of notes with
`buzzer_play()`.

`buzzer_play()` blocks for the duration of the sequence. Call it from a task that may
block, or from a dedicated feedback task.

Example devicetree:

```dts
buzzer {
    compatible = "pwm-buzzer";
    pwm = <&buzzer_pwm>;
};
```

License: [Apache v2.0](LICENSE-Apache-2.0.md)
