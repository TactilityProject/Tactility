# LSM6DS3 I2C Driver

A driver for the ST `LSM6DS3TR-C` 6-axis IMU (also accepts the register-compatible
`LSM6DS3`). It exposes `IMU_TYPE` / `struct ImuApi`, so apps use it through
`imu_read_accel()`, `imu_read_gyro()` and `imu_read_temperature()`.

The accelerometer is configured for ±8 g and the gyroscope for ±2000 °/s, both at 104 Hz.
A devicetree `mount-matrix` maps the sensor frame onto the device frame.

See https://www.st.com/resource/en/datasheet/lsm6ds3tr-c.pdf

License: [Apache v2.0](LICENSE-Apache-2.0.md)
