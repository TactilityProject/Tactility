# Sound module

Keeps the audio settings and picks the audio devices that the audio stream (`AUDIO_STREAM_TYPE`) uses.

- The default playback and recording device are set with `sound_set_default_device()`. A default device that isn't
  connected is kept: the audio stream picks a device automatically until it is connected again.
- A device that is connected becomes the default device of the directions that it supports, unless
  `sound_set_switch_to_new_devices()` turned this off.
- Volume and mute are saved per device and direction, also for devices that are disconnected. The audio service
  saves them when they change and applies them with `sound_apply_device_settings()` when the active device changes.
- The settings are saved in `settings.properties` in the user data folder of the `tactility.sound` service, with the
  file operations task (`<tactility/file_ops.h>`).

License: [Apache v2.0](LICENSE-Apache-2.0.md)
