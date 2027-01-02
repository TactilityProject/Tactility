#include <tactility/bundle.h>
#include <tactility/check.h>
#include <tactility/concurrent/dispatcher.h>
#include <tactility/concurrent/event_group.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/concurrent/timer.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/adc_controller.h>
#include <tactility/drivers/antenna_switch.h>
#include <tactility/drivers/audio_codec.h>
#include <tactility/drivers/audio_stream.h>
#include <tactility/drivers/backlight.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/bluetooth_hid_device.h>
#include <tactility/drivers/bluetooth_midi.h>
#include <tactility/drivers/bluetooth_serial.h>
#include <tactility/drivers/camera.h>
#include <tactility/drivers/compass.h>
#include <tactility/drivers/button.h>
#include <tactility/drivers/buzzer.h>
#include <tactility/drivers/display.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/grove.h>
#include <tactility/drivers/haptic.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/i2s_controller.h>
#include <tactility/drivers/i8080_controller.h>
#include <tactility/drivers/imu.h>
#include <tactility/drivers/hid.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/led_strip.h>
#include <tactility/drivers/radio.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/drivers/pwm.h>
#include <tactility/drivers/rgb_led.h>
#include <tactility/drivers/root.h>
#include <tactility/drivers/rtc.h>
#include <tactility/drivers/sdcard.h>
#include <tactility/drivers/spi_controller.h>
#include <tactility/drivers/vibration.h>
#include <tactility/drivers/gamepad.h>
#include <tactility/drivers/ble_midi_packet.h>
#include <tactility/drivers/midi.h>
#include <tactility/drivers/midi_port.h>
#include <tactility/drivers/mouse.h>
#include <tactility/drivers/nfc.h>
#include <tactility/drivers/touch.h>
#include <tactility/drivers/touchbar.h>
#include <tactility/drivers/trackball.h>
#include <tactility/drivers/uart_controller.h>
#include <tactility/drivers/usb_device_controller.h>
#include <tactility/drivers/usb_hid_device.h>
#include <tactility/drivers/usb_host.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/drivers/usb_host_msc.h>
#include <tactility/drivers/usb_midi_device.h>
#include <tactility/drivers/usb_midi_packet.h>
#include <tactility/drivers/usb_msc_device.h>
#include <tactility/drivers/wifi.h>
#include <tactility/error.h>
#include <tactility/event.h>
#include <tactility/firmware/firmware.h>
#include <tactility/file_ops.h>
#include <tactility/kernel_worker.h>
#include <tactility/filesystem/file.h>
#include <tactility/filesystem/file_system.h>
#include <tactility/filesystem/directory.h>
#include <tactility/filesystem/path.h>
#include <tactility/memory.h>
#include <tactility/network.h>
#include <tactility/module.h>
#include <tactility/paths.h>
#include <tactility/preferences.h>
#include <tactility/properties_file.h>
#include <tactility/radio_settings.h>
#include <tactility/safe_mode.h>
#include <tactility/device_event.h>
#include <tactility/driver_event.h>
#include <tactility/system_event.h>
#include <tactility/power.h>
#include <tactility/system_time.h>
#include <tactility/utf8.h>
#include <tactility/wifi_auto_scan.h>

#ifndef ESP_PLATFORM
#include <tactility/log.h>
#endif

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

/**
 * This file is a C file instead of C++, so we can import all headers as C code.
 * The intent is to catch errors that only show up when compiling as C and not as C++.
 * For example: wrong header includes.
 */
const struct ModuleSymbol KERNEL_SYMBOLS[] = {
    // device
    DEFINE_MODULE_SYMBOL(device_construct),
    DEFINE_MODULE_SYMBOL(device_destruct),
    DEFINE_MODULE_SYMBOL(device_add),
    DEFINE_MODULE_SYMBOL(device_remove),
    DEFINE_MODULE_SYMBOL(device_start),
    DEFINE_MODULE_SYMBOL(device_stop),
    DEFINE_MODULE_SYMBOL(device_stop_remove_destruct),
    DEFINE_MODULE_SYMBOL(device_create),
    DEFINE_MODULE_SYMBOL(device_destroy),
    DEFINE_MODULE_SYMBOL(device_set_release),
    DEFINE_MODULE_SYMBOL(device_stop_remove),
    DEFINE_MODULE_SYMBOL(device_construct_add_start_child),
    DEFINE_MODULE_SYMBOL(device_create_child),
    DEFINE_MODULE_SYMBOL(device_destroy_child),
    DEFINE_MODULE_SYMBOL(device_construct_add),
    DEFINE_MODULE_SYMBOL(device_construct_add_start),
    DEFINE_MODULE_SYMBOL(device_set_parent),
    DEFINE_MODULE_SYMBOL(device_get_parent),
    DEFINE_MODULE_SYMBOL(device_set_driver),
    DEFINE_MODULE_SYMBOL(device_get_driver),
    DEFINE_MODULE_SYMBOL(device_set_driver_data),
    DEFINE_MODULE_SYMBOL(device_get_driver_data),
    DEFINE_MODULE_SYMBOL(device_is_added),
    DEFINE_MODULE_SYMBOL(device_is_ready),
    DEFINE_MODULE_SYMBOL(device_is_compatible),
    DEFINE_MODULE_SYMBOL(device_lock),
    DEFINE_MODULE_SYMBOL(device_try_lock),
    DEFINE_MODULE_SYMBOL(device_unlock),
    DEFINE_MODULE_SYMBOL(device_get_child_count),
    DEFINE_MODULE_SYMBOL(device_get_type),
    DEFINE_MODULE_SYMBOL(device_for_each),
    DEFINE_MODULE_SYMBOL(device_for_each_child),
    DEFINE_MODULE_SYMBOL(device_for_each_of_type),
    DEFINE_MODULE_SYMBOL(device_exists_of_type),
    DEFINE_MODULE_SYMBOL(device_get),
    DEFINE_MODULE_SYMBOL(device_hotplug_register),
    DEFINE_MODULE_SYMBOL(device_hotplug_unregister),
    DEFINE_MODULE_SYMBOL(device_hotplug_notify),
    DEFINE_MODULE_SYMBOL(device_get_start_error),
    DEFINE_MODULE_SYMBOL(device_put),
    DEFINE_MODULE_SYMBOL(device_get_by_name),
    DEFINE_MODULE_SYMBOL(device_get_first_by_type),
    DEFINE_MODULE_SYMBOL(device_get_first_active_by_type),
    DEFINE_MODULE_SYMBOL(device_has_active_by_type),
    DEFINE_MODULE_SYMBOL(device_get_first_by_compatible),
    DEFINE_MODULE_SYMBOL(device_is_constructed),
    // driver
    DEFINE_MODULE_SYMBOL(driver_construct),
    DEFINE_MODULE_SYMBOL(driver_destruct),
    DEFINE_MODULE_SYMBOL(driver_add),
    DEFINE_MODULE_SYMBOL(driver_remove),
    DEFINE_MODULE_SYMBOL(driver_construct_add),
    DEFINE_MODULE_SYMBOL(driver_remove_destruct),
    DEFINE_MODULE_SYMBOL(driver_get_owner),
    DEFINE_MODULE_SYMBOL(driver_is_in_use),
    DEFINE_MODULE_SYMBOL(driver_bind),
    DEFINE_MODULE_SYMBOL(driver_unbind),
    DEFINE_MODULE_SYMBOL(driver_is_compatible),
    DEFINE_MODULE_SYMBOL(driver_find_compatible),
    DEFINE_MODULE_SYMBOL(driver_get_device_type),
    // drivers/audio_codec
    DEFINE_MODULE_SYMBOL(audio_codec_open),
    DEFINE_MODULE_SYMBOL(audio_codec_close),
    DEFINE_MODULE_SYMBOL(audio_codec_read),
    DEFINE_MODULE_SYMBOL(audio_codec_write),
    DEFINE_MODULE_SYMBOL(audio_codec_set_volume),
    DEFINE_MODULE_SYMBOL(audio_codec_get_volume),
    DEFINE_MODULE_SYMBOL(audio_codec_set_mute),
    DEFINE_MODULE_SYMBOL(audio_codec_get_mute),
    DEFINE_MODULE_SYMBOL(audio_codec_get_native_sample_rate),
    DEFINE_MODULE_SYMBOL(audio_codec_get_native_channels),
    DEFINE_MODULE_SYMBOL(audio_codec_get_capabilities),
    DEFINE_MODULE_SYMBOL(audio_codec_get_input_gain_multiplier),
    DEFINE_MODULE_SYMBOL(AUDIO_CODEC_TYPE),
    // drivers/audio_stream
    DEFINE_MODULE_SYMBOL(audio_stream_open_input),
    DEFINE_MODULE_SYMBOL(audio_stream_open_output),
    DEFINE_MODULE_SYMBOL(audio_stream_read),
    DEFINE_MODULE_SYMBOL(audio_stream_write),
    DEFINE_MODULE_SYMBOL(audio_stream_close),
    DEFINE_MODULE_SYMBOL(audio_stream_set_volume),
    DEFINE_MODULE_SYMBOL(audio_stream_get_volume),
    DEFINE_MODULE_SYMBOL(audio_stream_set_mute),
    DEFINE_MODULE_SYMBOL(audio_stream_get_mute),
    DEFINE_MODULE_SYMBOL(audio_stream_set_enabled),
    DEFINE_MODULE_SYMBOL(audio_stream_get_enabled),
    DEFINE_MODULE_SYMBOL(audio_stream_is_supported),
    DEFINE_MODULE_SYMBOL(audio_stream_set_change_callback),
    DEFINE_MODULE_SYMBOL(audio_stream_set_preferred_codec),
    DEFINE_MODULE_SYMBOL(audio_stream_get_codec),
    DEFINE_MODULE_SYMBOL(AUDIO_STREAM_TYPE),
    // drivers/adc_controller
    DEFINE_MODULE_SYMBOL(adc_controller_read_raw),
    DEFINE_MODULE_SYMBOL(adc_channel_read_raw),
    DEFINE_MODULE_SYMBOL(ADC_CONTROLLER_TYPE),
    // drivers/backlight
    DEFINE_MODULE_SYMBOL(backlight_set_brightness),
    DEFINE_MODULE_SYMBOL(backlight_set_brightness_default),
    DEFINE_MODULE_SYMBOL(backlight_get_brightness),
    DEFINE_MODULE_SYMBOL(backlight_get_min_brightness),
    DEFINE_MODULE_SYMBOL(backlight_get_max_brightness),
    DEFINE_MODULE_SYMBOL(BACKLIGHT_TYPE),
    // drivers/display
    DEFINE_MODULE_SYMBOL(display_set_hook),
    DEFINE_MODULE_SYMBOL(display_has_capability),
    DEFINE_MODULE_SYMBOL(display_reset),
    DEFINE_MODULE_SYMBOL(display_init),
    DEFINE_MODULE_SYMBOL(display_draw_bitmap),
    DEFINE_MODULE_SYMBOL(display_clear),
    DEFINE_MODULE_SYMBOL(display_refresh),
    DEFINE_MODULE_SYMBOL(display_mirror),
    DEFINE_MODULE_SYMBOL(display_swap_xy),
    DEFINE_MODULE_SYMBOL(display_get_swap_xy),
    DEFINE_MODULE_SYMBOL(display_get_mirror_x),
    DEFINE_MODULE_SYMBOL(display_get_mirror_y),
    DEFINE_MODULE_SYMBOL(display_set_gap),
    DEFINE_MODULE_SYMBOL(display_invert_color),
    DEFINE_MODULE_SYMBOL(display_disp_on_off),
    DEFINE_MODULE_SYMBOL(display_disp_sleep),
    DEFINE_MODULE_SYMBOL(display_get_color_format),
    DEFINE_MODULE_SYMBOL(display_get_resolution_x),
    DEFINE_MODULE_SYMBOL(display_get_resolution_y),
    DEFINE_MODULE_SYMBOL(display_get_frame_buffer),
    DEFINE_MODULE_SYMBOL(display_get_frame_buffer_count),
    DEFINE_MODULE_SYMBOL(display_get_backlight),
    DEFINE_MODULE_SYMBOL(display_get_shape),
    DEFINE_MODULE_SYMBOL(DISPLAY_TYPE),
    // filesystem/fs.h
    DEFINE_MODULE_SYMBOL(file_system_mount),
    DEFINE_MODULE_SYMBOL(file_system_unmount),
    DEFINE_MODULE_SYMBOL(file_system_is_mounted),
    DEFINE_MODULE_SYMBOL(file_system_get_path),
    DEFINE_MODULE_SYMBOL(file_system_get_usage),
    DEFINE_MODULE_SYMBOL(file_system_for_each),
    DEFINE_MODULE_SYMBOL(file_system_for_each_mounted),
    // filesystem/file.h
    DEFINE_MODULE_SYMBOL(file_exists),
    DEFINE_MODULE_SYMBOL(file_read_binary),
    DEFINE_MODULE_SYMBOL(file_write_binary),
    DEFINE_MODULE_SYMBOL(file_replace),
    DEFINE_MODULE_SYMBOL(file_replace_recover),
    DEFINE_MODULE_SYMBOL(file_replace_recover_directory),
    DEFINE_MODULE_SYMBOL(file_replace_remove),
    DEFINE_MODULE_SYMBOL(file_remove),
    DEFINE_MODULE_SYMBOL(file_copy),
    DEFINE_MODULE_SYMBOL(file_move),
    DEFINE_MODULE_SYMBOL(file_touch),
    // filesystem/directory.h
    DEFINE_MODULE_SYMBOL(directory_list),
    DEFINE_MODULE_SYMBOL(directory_make),
    DEFINE_MODULE_SYMBOL(path_is_inside),
    DEFINE_MODULE_SYMBOL(directory_remove),
    DEFINE_MODULE_SYMBOL(directory_remove_tree),
    // filesystem/path.h
    DEFINE_MODULE_SYMBOL(path_exists),
    DEFINE_MODULE_SYMBOL(path_normalize),
    DEFINE_MODULE_SYMBOL(path_tree_size),
    // memory
    DEFINE_MODULE_SYMBOL(MEMORY_POLICY_DEFAULT),
    DEFINE_MODULE_SYMBOL(memory_log_stats),
    DEFINE_MODULE_SYMBOL(memory_alloc_with_policy),
    DEFINE_MODULE_SYMBOL(memory_realloc_with_policy),
    DEFINE_MODULE_SYMBOL(memory_calloc_with_policy),
    DEFINE_MODULE_SYMBOL(memory_alloc),
    DEFINE_MODULE_SYMBOL(memory_calloc),
    DEFINE_MODULE_SYMBOL(memory_realloc),
    DEFINE_MODULE_SYMBOL(memory_free),
    DEFINE_MODULE_SYMBOL(memory_heap_free),
    DEFINE_MODULE_SYMBOL(memory_heap_total),
    DEFINE_MODULE_SYMBOL(memory_heap_largest_block),
    DEFINE_MODULE_SYMBOL(memory_external_total),
    DEFINE_MODULE_SYMBOL(memory_external_free),
    DEFINE_MODULE_SYMBOL(memory_external_largest_block),
    // drivers/gpio_controller
    DEFINE_MODULE_SYMBOL(gpio_descriptor_acquire),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_release),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_set_level),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_get_level),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_set_flags),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_get_flags),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_has_flags),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_get_native_pin_number),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_get_pin_number),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_get_owner_type),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_add_callback),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_remove_callback),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_enable_interrupt),
    DEFINE_MODULE_SYMBOL(gpio_descriptor_disable_interrupt),
    DEFINE_MODULE_SYMBOL(gpio_controller_get_pin_count),
    DEFINE_MODULE_SYMBOL(gpio_controller_init_descriptors),
    DEFINE_MODULE_SYMBOL(gpio_controller_deinit_descriptors),
    DEFINE_MODULE_SYMBOL(gpio_controller_get_controller_context),
    DEFINE_MODULE_SYMBOL(gpio_controller_get_level),
    DEFINE_MODULE_SYMBOL(gpio_controller_get_flags),
    // drivers/antenna_switch
    DEFINE_MODULE_SYMBOL(antenna_switch_set_antenna),
    DEFINE_MODULE_SYMBOL(antenna_switch_get_antenna),
    DEFINE_MODULE_SYMBOL(ANTENNA_SWITCH_TYPE),
    DEFINE_MODULE_SYMBOL(GPIO_CONTROLLER_TYPE),
    // drivers/grove
    DEFINE_MODULE_SYMBOL(grove_set_mode),
    DEFINE_MODULE_SYMBOL(grove_get_mode),
    DEFINE_MODULE_SYMBOL(GROVE_TYPE),
    // drivers/haptic
    DEFINE_MODULE_SYMBOL(haptic_set_waveform),
    DEFINE_MODULE_SYMBOL(haptic_select_library),
    DEFINE_MODULE_SYMBOL(haptic_start_playback),
    DEFINE_MODULE_SYMBOL(haptic_stop_playback),
    DEFINE_MODULE_SYMBOL(HAPTIC_TYPE),
    // drivers/i2c_controller
    DEFINE_MODULE_SYMBOL(i2c_controller_read),
    DEFINE_MODULE_SYMBOL(i2c_controller_write),
    DEFINE_MODULE_SYMBOL(i2c_controller_write_read),
    DEFINE_MODULE_SYMBOL(i2c_controller_read_register),
    DEFINE_MODULE_SYMBOL(i2c_controller_write_register),
    DEFINE_MODULE_SYMBOL(i2c_controller_write_register_array),
    DEFINE_MODULE_SYMBOL(i2c_controller_has_device_at_address),
    DEFINE_MODULE_SYMBOL(i2c_controller_register8_set),
    DEFINE_MODULE_SYMBOL(i2c_controller_register8_get),
    DEFINE_MODULE_SYMBOL(i2c_controller_register8_set_bits),
    DEFINE_MODULE_SYMBOL(i2c_controller_register8_reset_bits),
    DEFINE_MODULE_SYMBOL(i2c_controller_register16le_get),
    DEFINE_MODULE_SYMBOL(i2c_controller_register16le_set),
    DEFINE_MODULE_SYMBOL(i2c_controller_register16be_get),
    DEFINE_MODULE_SYMBOL(i2c_controller_register16be_set),
    DEFINE_MODULE_SYMBOL(I2C_CONTROLLER_TYPE),
    // drivers/i2s_controller
    DEFINE_MODULE_SYMBOL(i2s_controller_read),
    DEFINE_MODULE_SYMBOL(i2s_controller_write),
    DEFINE_MODULE_SYMBOL(i2s_controller_set_config),
    DEFINE_MODULE_SYMBOL(i2s_controller_get_config),
    DEFINE_MODULE_SYMBOL(i2s_controller_reset),
    DEFINE_MODULE_SYMBOL(i2s_controller_set_rx_tdm_config),
    DEFINE_MODULE_SYMBOL(i2s_controller_set_rx_pdm_config),
    DEFINE_MODULE_SYMBOL(i2s_controller_disable_direction),
    DEFINE_MODULE_SYMBOL(I2S_CONTROLLER_TYPE),
    // drivers/i8080_controller
    DEFINE_MODULE_SYMBOL(I8080_CONTROLLER_TYPE),
    // drivers/compass
    DEFINE_MODULE_SYMBOL(compass_read_field),
    DEFINE_MODULE_SYMBOL(compass_read_heading),
    DEFINE_MODULE_SYMBOL(COMPASS_TYPE),
    // drivers/nfc
    DEFINE_MODULE_SYMBOL(nfc_get_technologies),
    DEFINE_MODULE_SYMBOL(nfc_set_field_enabled),
    DEFINE_MODULE_SYMBOL(nfc_detect),
    DEFINE_MODULE_SYMBOL(nfc_transceive),
    DEFINE_MODULE_SYMBOL(nfc_type2_write_page),
    DEFINE_MODULE_SYMBOL(nfc_mifare_authenticate),
    DEFINE_MODULE_SYMBOL(NFC_TYPE),
    // drivers/vibration
    DEFINE_MODULE_SYMBOL(vibration_set_strength),
    DEFINE_MODULE_SYMBOL(vibration_pulse),
    DEFINE_MODULE_SYMBOL(VIBRATION_TYPE),
    // drivers/buzzer
    DEFINE_MODULE_SYMBOL(buzzer_play),
    DEFINE_MODULE_SYMBOL(buzzer_stop),
    DEFINE_MODULE_SYMBOL(buzzer_is_playing),
    DEFINE_MODULE_SYMBOL(BUZZER_TYPE),
    // drivers/imu
    DEFINE_MODULE_SYMBOL(imu_read_accel),
    DEFINE_MODULE_SYMBOL(imu_read_gyro),
    DEFINE_MODULE_SYMBOL(imu_read_temperature),
    DEFINE_MODULE_SYMBOL(IMU_TYPE),
    // drivers/button
    DEFINE_MODULE_SYMBOL(button_event_channel),
    DEFINE_MODULE_SYMBOL(button_emit_event),
    DEFINE_MODULE_SYMBOL(button_is_pressed),
    DEFINE_MODULE_SYMBOL(button_subscribe),
    DEFINE_MODULE_SYMBOL(button_unsubscribe),
    DEFINE_MODULE_SYMBOL(button_poll),
    DEFINE_MODULE_SYMBOL(button_callback_add),
    DEFINE_MODULE_SYMBOL(button_callback_remove),
    DEFINE_MODULE_SYMBOL(BUTTON_TYPE),
    // drivers/ble_peer
    DEFINE_MODULE_SYMBOL(ble_uuid_from_16),
    DEFINE_MODULE_SYMBOL(ble_uuid_parse),
    DEFINE_MODULE_SYMBOL(ble_uuid_to_16),
    DEFINE_MODULE_SYMBOL(ble_uuid_equals),
    DEFINE_MODULE_SYMBOL(ble_uuid_to_string),
    DEFINE_MODULE_SYMBOL(ble_peer_add_start),
    DEFINE_MODULE_SYMBOL(ble_peer_notify),
    DEFINE_MODULE_SYMBOL(ble_peer_get_address),
    DEFINE_MODULE_SYMBOL(ble_peer_get_name),
    DEFINE_MODULE_SYMBOL(ble_peer_get_services),
    DEFINE_MODULE_SYMBOL(ble_peer_find_service),
    DEFINE_MODULE_SYMBOL(ble_gatt_service_find_characteristic),
    DEFINE_MODULE_SYMBOL(ble_gatt_characteristic_find_descriptor),
    DEFINE_MODULE_SYMBOL(ble_peer_read),
    DEFINE_MODULE_SYMBOL(ble_peer_write),
    DEFINE_MODULE_SYMBOL(ble_peer_set_notify),
    DEFINE_MODULE_SYMBOL(ble_peer_get_mtu),
    DEFINE_MODULE_SYMBOL(ble_peer_disconnect),
    DEFINE_MODULE_SYMBOL(ble_peer_is_supported),
    DEFINE_MODULE_SYMBOL(ble_peer_is_connected),
    DEFINE_MODULE_SYMBOL(ble_peer_get_rssi),
    DEFINE_MODULE_SYMBOL(ble_peer_set_connection_params),
    DEFINE_MODULE_SYMBOL(ble_peer_set_phy),
    DEFINE_MODULE_SYMBOL(ble_peer_set_data_length),
    DEFINE_MODULE_SYMBOL(BLE_PEER_TYPE),
    // drivers/hid
    DEFINE_MODULE_SYMBOL(hid_device_add_start),
    DEFINE_MODULE_SYMBOL(hid_report_input),
    DEFINE_MODULE_SYMBOL(hid_get_info),
    DEFINE_MODULE_SYMBOL(hid_get_report_descriptor),
    DEFINE_MODULE_SYMBOL(hid_send_report),
    DEFINE_MODULE_SYMBOL(hid_consumer_key_callback_add),
    DEFINE_MODULE_SYMBOL(hid_consumer_key_callback_remove),
    DEFINE_MODULE_SYMBOL(hid_emit_consumer_key),
    DEFINE_MODULE_SYMBOL(hid_descriptor_parse),
    DEFINE_MODULE_SYMBOL(hid_descriptor_get_report_length),
    DEFINE_MODULE_SYMBOL(hid_descriptor_uses_report_ids),
    DEFINE_MODULE_SYMBOL(hid_field_get_value),
    DEFINE_MODULE_SYMBOL(hid_field_get_usage),
    DEFINE_MODULE_SYMBOL(HID_DEVICE_TYPE),
    // drivers/keyboard
    DEFINE_MODULE_SYMBOL(keyboard_event_channel),
    DEFINE_MODULE_SYMBOL(keyboard_poll_event),
    DEFINE_MODULE_SYMBOL(keyboard_read_key),
    DEFINE_MODULE_SYMBOL(keyboard_subscribe),
    DEFINE_MODULE_SYMBOL(keyboard_unsubscribe),
    DEFINE_MODULE_SYMBOL(keyboard_poll),
    DEFINE_MODULE_SYMBOL(KEYBOARD_TYPE),
    // drivers/led_strip
    DEFINE_MODULE_SYMBOL(led_strip_set_single_led_color),
    DEFINE_MODULE_SYMBOL(led_strip_set_single_led_color_and_brightness),
    DEFINE_MODULE_SYMBOL(led_strip_set_led_range_color),
    DEFINE_MODULE_SYMBOL(led_strip_set_led_range_color_and_brightness),
    DEFINE_MODULE_SYMBOL(led_strip_fill_led_range_color),
    DEFINE_MODULE_SYMBOL(led_strip_fill_led_range_color_and_brightness),
    DEFINE_MODULE_SYMBOL(led_strip_set_brightness),
    DEFINE_MODULE_SYMBOL(led_strip_show),
    DEFINE_MODULE_SYMBOL(led_strip_clear),
    DEFINE_MODULE_SYMBOL(led_strip_get_length),
    DEFINE_MODULE_SYMBOL(LED_STRIP_TYPE),
    // drivers/paths
    DEFINE_MODULE_SYMBOL(paths_get_root_path),
    DEFINE_MODULE_SYMBOL(paths_is_root_mounted),
    DEFINE_MODULE_SYMBOL(paths_get_data_path),
    DEFINE_MODULE_SYMBOL(paths_get_temp_path),
    // drivers/power_controller
    DEFINE_MODULE_SYMBOL(power_controller_supports),
    DEFINE_MODULE_SYMBOL(power_controller_get_wake_sources),
    DEFINE_MODULE_SYMBOL(power_controller_get_wake_cause),
    DEFINE_MODULE_SYMBOL(power_controller_request),
    DEFINE_MODULE_SYMBOL(POWER_CONTROLLER_TYPE),
    // drivers/power_supply
    DEFINE_MODULE_SYMBOL(power_supply_supports_property),
    DEFINE_MODULE_SYMBOL(power_supply_get_property),
    DEFINE_MODULE_SYMBOL(power_supply_powers_system),
    DEFINE_MODULE_SYMBOL(power_supply_supports_charge_control),
    DEFINE_MODULE_SYMBOL(power_supply_is_allowed_to_charge),
    DEFINE_MODULE_SYMBOL(power_supply_set_allowed_to_charge),
    DEFINE_MODULE_SYMBOL(power_supply_supports_quick_charge),
    DEFINE_MODULE_SYMBOL(power_supply_is_quick_charge_enabled),
    DEFINE_MODULE_SYMBOL(power_supply_set_quick_charge_enabled),
    DEFINE_MODULE_SYMBOL(power_supply_supports_power_output),
    DEFINE_MODULE_SYMBOL(power_supply_is_power_output_enabled),
    DEFINE_MODULE_SYMBOL(power_supply_set_power_output_enabled),
    DEFINE_MODULE_SYMBOL(POWER_SUPPLY_TYPE),
    // drivers/pwm
    DEFINE_MODULE_SYMBOL(pwm_set_period),
    DEFINE_MODULE_SYMBOL(pwm_get_period),
    DEFINE_MODULE_SYMBOL(pwm_set_duty),
    DEFINE_MODULE_SYMBOL(pwm_get_duty),
    DEFINE_MODULE_SYMBOL(pwm_set_inverted),
    DEFINE_MODULE_SYMBOL(pwm_is_inverted),
    DEFINE_MODULE_SYMBOL(pwm_enable),
    DEFINE_MODULE_SYMBOL(pwm_disable),
    DEFINE_MODULE_SYMBOL(pwm_is_enabled),
    DEFINE_MODULE_SYMBOL(PWM_TYPE),
    // drivers/rgb_led
    DEFINE_MODULE_SYMBOL(rgb_led_set_color),
    DEFINE_MODULE_SYMBOL(rgb_led_get_color),
    DEFINE_MODULE_SYMBOL(rgb_led_enable),
    DEFINE_MODULE_SYMBOL(rgb_led_disable),
    DEFINE_MODULE_SYMBOL(RGB_LED_TYPE),
    // drivers/root
    DEFINE_MODULE_SYMBOL(root_is_model),
    // drivers/rtc
    DEFINE_MODULE_SYMBOL(rtc_get_time),
    DEFINE_MODULE_SYMBOL(rtc_set_time),
    DEFINE_MODULE_SYMBOL(rtc_datetime_is_valid),
    DEFINE_MODULE_SYMBOL(RTC_TYPE),
    // drivers/sdcard
    DEFINE_MODULE_SYMBOL(SDCARD_TYPE),
    // drivers/gamepad
    DEFINE_MODULE_SYMBOL(gamepad_get_info),
    DEFINE_MODULE_SYMBOL(gamepad_get_state),
    DEFINE_MODULE_SYMBOL(gamepad_set_rumble),
    DEFINE_MODULE_SYMBOL(gamepad_event_channel),
    DEFINE_MODULE_SYMBOL(gamepad_axes_event_channel),
    DEFINE_MODULE_SYMBOL(gamepad_subscribe),
    DEFINE_MODULE_SYMBOL(gamepad_unsubscribe),
    DEFINE_MODULE_SYMBOL(gamepad_poll),
    DEFINE_MODULE_SYMBOL(gamepad_publish),
    DEFINE_MODULE_SYMBOL(GAMEPAD_TYPE),
    // drivers/midi
    DEFINE_MODULE_SYMBOL(midi_get_info),
    DEFINE_MODULE_SYMBOL(midi_send),
    DEFINE_MODULE_SYMBOL(midi_event_channel),
    DEFINE_MODULE_SYMBOL(midi_sysex_event_channel),
    DEFINE_MODULE_SYMBOL(midi_event_emit),
    DEFINE_MODULE_SYMBOL(midi_sysex_event_emit),
    DEFINE_MODULE_SYMBOL(midi_parser_feed),
    DEFINE_MODULE_SYMBOL(midi_parser_is_idle),
    DEFINE_MODULE_SYMBOL(midi_parser_receive),
    DEFINE_MODULE_SYMBOL(MIDI_TYPE),
    // drivers/midi_port
    DEFINE_MODULE_SYMBOL(midi_port_create),
    DEFINE_MODULE_SYMBOL(midi_port_set_connected),
    DEFINE_MODULE_SYMBOL(midi_port_disconnect),
    DEFINE_MODULE_SYMBOL(midi_port_free),
    DEFINE_MODULE_SYMBOL(midi_port_get_device),
    // drivers/ble_midi_packet
    DEFINE_MODULE_SYMBOL(ble_midi_encode),
    DEFINE_MODULE_SYMBOL(ble_midi_receive),
    // drivers/usb_midi_packet
    DEFINE_MODULE_SYMBOL(usb_midi_encode),
    DEFINE_MODULE_SYMBOL(usb_midi_receive),
    // drivers/mouse
    DEFINE_MODULE_SYMBOL(mouse_read_delta),
    DEFINE_MODULE_SYMBOL(mouse_get_button_count),
    DEFINE_MODULE_SYMBOL(mouse_get_button_pressed),
    DEFINE_MODULE_SYMBOL(mouse_read_wheel),
    DEFINE_MODULE_SYMBOL(MOUSE_TYPE),
    // drivers/spi_controller
    DEFINE_MODULE_SYMBOL(spi_controller_lock),
    DEFINE_MODULE_SYMBOL(spi_controller_try_lock),
    DEFINE_MODULE_SYMBOL(spi_controller_unlock),
    DEFINE_MODULE_SYMBOL(spi_controller_add_device),
    DEFINE_MODULE_SYMBOL(spi_controller_remove_device),
    DEFINE_MODULE_SYMBOL(spi_controller_transmit),
    DEFINE_MODULE_SYMBOL(spi_controller_acquire_bus),
    DEFINE_MODULE_SYMBOL(spi_controller_release_bus),
    DEFINE_MODULE_SYMBOL(spi_controller_lock_bus_of),
    DEFINE_MODULE_SYMBOL(spi_controller_unlock_bus_of),
    DEFINE_MODULE_SYMBOL(SPI_CONTROLLER_TYPE),
    // drivers/touch
    DEFINE_MODULE_SYMBOL(touch_enter_sleep),
    DEFINE_MODULE_SYMBOL(touch_exit_sleep),
    DEFINE_MODULE_SYMBOL(touch_read_data),
    DEFINE_MODULE_SYMBOL(touch_get_touched_points),
    DEFINE_MODULE_SYMBOL(touch_set_swap_xy),
    DEFINE_MODULE_SYMBOL(touch_get_swap_xy),
    DEFINE_MODULE_SYMBOL(touch_set_mirror_x),
    DEFINE_MODULE_SYMBOL(touch_get_mirror_x),
    DEFINE_MODULE_SYMBOL(touch_set_mirror_y),
    DEFINE_MODULE_SYMBOL(touch_get_mirror_y),
    DEFINE_MODULE_SYMBOL(TOUCH_TYPE),
    // drivers/touchbar
    DEFINE_MODULE_SYMBOL(touchbar_read_state),
    DEFINE_MODULE_SYMBOL(touchbar_recalibrate),
    DEFINE_MODULE_SYMBOL(touchbar_has_capability),
    DEFINE_MODULE_SYMBOL(touchbar_emit_event),
    DEFINE_MODULE_SYMBOL(touchbar_subscribe),
    DEFINE_MODULE_SYMBOL(touchbar_unsubscribe),
    DEFINE_MODULE_SYMBOL(touchbar_poll),
    DEFINE_MODULE_SYMBOL(TOUCHBAR_TYPE),
    // drivers/trackball
    DEFINE_MODULE_SYMBOL(trackball_read_delta),
    DEFINE_MODULE_SYMBOL(trackball_get_button_pressed),
    DEFINE_MODULE_SYMBOL(trackball_set_settings),
    DEFINE_MODULE_SYMBOL(trackball_get_settings),
    DEFINE_MODULE_SYMBOL(trackball_settings_get_default),
    DEFINE_MODULE_SYMBOL(TRACKBALL_TYPE),
    // drivers/uart_controller
    DEFINE_MODULE_SYMBOL(uart_controller_open),
    DEFINE_MODULE_SYMBOL(uart_controller_close),
    DEFINE_MODULE_SYMBOL(uart_controller_is_open),
    DEFINE_MODULE_SYMBOL(uart_controller_read_byte),
    DEFINE_MODULE_SYMBOL(uart_controller_read_bytes),
    DEFINE_MODULE_SYMBOL(uart_controller_read_until),
    DEFINE_MODULE_SYMBOL(uart_controller_write_byte),
    DEFINE_MODULE_SYMBOL(uart_controller_write_bytes),
    DEFINE_MODULE_SYMBOL(uart_controller_set_config),
    DEFINE_MODULE_SYMBOL(uart_controller_get_config),
    DEFINE_MODULE_SYMBOL(uart_controller_get_available),
    DEFINE_MODULE_SYMBOL(uart_controller_flush_input),
    DEFINE_MODULE_SYMBOL(UART_CONTROLLER_TYPE),
    // drivers/bluetooth
    DEFINE_MODULE_SYMBOL(bluetooth_get_radio_state),
    DEFINE_MODULE_SYMBOL(bluetooth_set_radio_enabled),
    DEFINE_MODULE_SYMBOL(bluetooth_is_radio_on_or_pending),
    DEFINE_MODULE_SYMBOL(bluetooth_scan_start),
    DEFINE_MODULE_SYMBOL(bluetooth_scan_stop),
    DEFINE_MODULE_SYMBOL(bluetooth_is_scanning),
    DEFINE_MODULE_SYMBOL(bluetooth_is_peripheral_active),
    DEFINE_MODULE_SYMBOL(bluetooth_pair),
    DEFINE_MODULE_SYMBOL(bluetooth_unpair),
    DEFINE_MODULE_SYMBOL(bluetooth_get_paired_peers),
    DEFINE_MODULE_SYMBOL(bluetooth_host_connect),
    DEFINE_MODULE_SYMBOL(bluetooth_host_disconnect),
    DEFINE_MODULE_SYMBOL(bluetooth_host_connect_any),
    DEFINE_MODULE_SYMBOL(bluetooth_pair_respond),
    DEFINE_MODULE_SYMBOL(bluetooth_set_pair_agent),
    DEFINE_MODULE_SYMBOL(bluetooth_get_connected_peers),
    DEFINE_MODULE_SYMBOL(bluetooth_event_channel),
    DEFINE_MODULE_SYMBOL(bluetooth_peer_found_event_channel),
    DEFINE_MODULE_SYMBOL(bluetooth_event_emit),
    DEFINE_MODULE_SYMBOL(bluetooth_event_subscribe),
    DEFINE_MODULE_SYMBOL(bluetooth_event_unsubscribe),
    DEFINE_MODULE_SYMBOL(bluetooth_event_poll),
    DEFINE_MODULE_SYMBOL(bluetooth_set_device_name),
    DEFINE_MODULE_SYMBOL(bluetooth_get_device_name),
    DEFINE_MODULE_SYMBOL(bluetooth_set_identity),
    DEFINE_MODULE_SYMBOL(bluetooth_get_identity),
    DEFINE_MODULE_SYMBOL(BLUETOOTH_TYPE),
    // drivers/bluetooth_serial
    DEFINE_MODULE_SYMBOL(bluetooth_serial_get),
    DEFINE_MODULE_SYMBOL(bluetooth_serial_start),
    DEFINE_MODULE_SYMBOL(bluetooth_serial_stop),
    DEFINE_MODULE_SYMBOL(bluetooth_serial_write),
    DEFINE_MODULE_SYMBOL(bluetooth_serial_read),
    DEFINE_MODULE_SYMBOL(bluetooth_serial_is_connected),
    DEFINE_MODULE_SYMBOL(BLUETOOTH_SERIAL_TYPE),
    // drivers/bluetooth_midi
    DEFINE_MODULE_SYMBOL(bluetooth_midi_get),
    DEFINE_MODULE_SYMBOL(bluetooth_midi_start),
    DEFINE_MODULE_SYMBOL(bluetooth_midi_stop),
    DEFINE_MODULE_SYMBOL(bluetooth_midi_send),
    DEFINE_MODULE_SYMBOL(bluetooth_midi_is_connected),
    DEFINE_MODULE_SYMBOL(BLUETOOTH_MIDI_TYPE),
    // drivers/bluetooth_hid_device
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_get),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_start),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_stop),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_send_key),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_send_keyboard),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_send_consumer),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_send_mouse),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_send_gamepad),
    DEFINE_MODULE_SYMBOL(bluetooth_hid_device_is_connected),
    DEFINE_MODULE_SYMBOL(BLUETOOTH_HID_DEVICE_TYPE),
    // drivers/camera
    DEFINE_MODULE_SYMBOL(camera_open),
    DEFINE_MODULE_SYMBOL(camera_close),
    DEFINE_MODULE_SYMBOL(camera_get_frame),
    DEFINE_MODULE_SYMBOL(camera_release_frame),
    DEFINE_MODULE_SYMBOL(camera_get_width),
    DEFINE_MODULE_SYMBOL(camera_get_height),
    DEFINE_MODULE_SYMBOL(camera_set_rotation),
    DEFINE_MODULE_SYMBOL(camera_capture_jpeg),
    DEFINE_MODULE_SYMBOL(camera_has_flash),
    DEFINE_MODULE_SYMBOL(camera_set_flash),
    DEFINE_MODULE_SYMBOL(CAMERA_TYPE),
    // drivers/wifi
    DEFINE_MODULE_SYMBOL(wifi_set_radio_on),
    DEFINE_MODULE_SYMBOL(wifi_set_radio_off),
    DEFINE_MODULE_SYMBOL(wifi_get_radio_state),
    DEFINE_MODULE_SYMBOL(wifi_get_station_state),
    DEFINE_MODULE_SYMBOL(wifi_get_access_point_state),
    DEFINE_MODULE_SYMBOL(wifi_is_scanning),
    DEFINE_MODULE_SYMBOL(wifi_scan),
    DEFINE_MODULE_SYMBOL(wifi_get_scan_results),
    DEFINE_MODULE_SYMBOL(wifi_station_get_ipv4_address),
    DEFINE_MODULE_SYMBOL(wifi_station_get_target_ssid),
    DEFINE_MODULE_SYMBOL(wifi_station_connect),
    DEFINE_MODULE_SYMBOL(wifi_station_disconnect),
    DEFINE_MODULE_SYMBOL(wifi_station_get_rssi),
    DEFINE_MODULE_SYMBOL(wifi_access_point_start),
    DEFINE_MODULE_SYMBOL(wifi_access_point_stop),
    DEFINE_MODULE_SYMBOL(wifi_access_point_get_ipv4_address),
    DEFINE_MODULE_SYMBOL(wifi_event_channel),
    DEFINE_MODULE_SYMBOL(wifi_event_emit),
    DEFINE_MODULE_SYMBOL(wifi_event_subscribe),
    DEFINE_MODULE_SYMBOL(wifi_event_unsubscribe),
    DEFINE_MODULE_SYMBOL(wifi_event_poll),
    DEFINE_MODULE_SYMBOL(wifi_get_firmware_ops),
    DEFINE_MODULE_SYMBOL(WIFI_TYPE),
    // firmware
    DEFINE_MODULE_SYMBOL(firmware_register),
    DEFINE_MODULE_SYMBOL(firmware_unregister),
    DEFINE_MODULE_SYMBOL(firmware_get),
    DEFINE_MODULE_SYMBOL(firmware_for_each),
    // safe_mode
    DEFINE_MODULE_SYMBOL(safe_mode_is_active),
    // power
    DEFINE_MODULE_SYMBOL(power_is_supported),
    DEFINE_MODULE_SYMBOL(power_is_supported_with_wake_time),
    DEFINE_MODULE_SYMBOL(power_request),
    DEFINE_MODULE_SYMBOL(power_get_wake_cause),
    // system_event
    DEFINE_MODULE_SYMBOL(system_event_callback_add),
    DEFINE_MODULE_SYMBOL(system_event_callback_remove),
    DEFINE_MODULE_SYMBOL(system_event_emit),
    DEFINE_MODULE_SYMBOL(system_event_channel),
    DEFINE_MODULE_SYMBOL(device_event_channel),
    DEFINE_MODULE_SYMBOL(driver_event_channel),
    DEFINE_MODULE_SYMBOL(event_subscribe_callback),
    DEFINE_MODULE_SYMBOL(event_subscribe_queue),
    DEFINE_MODULE_SYMBOL(event_subscription_detach_group),
    DEFINE_MODULE_SYMBOL(event_subscription_get_bit),
    DEFINE_MODULE_SYMBOL(event_poll),
    DEFINE_MODULE_SYMBOL(event_take_lost),
    DEFINE_MODULE_SYMBOL(event_unsubscribe),
    DEFINE_MODULE_SYMBOL(event_emit),
    DEFINE_MODULE_SYMBOL(system_event_subscribe),
    DEFINE_MODULE_SYMBOL(system_event_unsubscribe),
    DEFINE_MODULE_SYMBOL(system_event_poll),
    DEFINE_MODULE_SYMBOL(system_event_get_data),
    // system_time
    DEFINE_MODULE_SYMBOL(system_time_set_function),
    DEFINE_MODULE_SYMBOL(system_time_set),
    DEFINE_MODULE_SYMBOL(system_time_is_synced),
    // network
    DEFINE_MODULE_SYMBOL(network_is_available),
    // wifi_auto_scan
    DEFINE_MODULE_SYMBOL(wifi_auto_scan_set_paused),
    // drivers/radio
    DEFINE_MODULE_SYMBOL(radio_get_state),
    DEFINE_MODULE_SYMBOL(radio_set_enabled),
    DEFINE_MODULE_SYMBOL(radio_set_modulation),
    DEFINE_MODULE_SYMBOL(radio_get_modulation),
    DEFINE_MODULE_SYMBOL(radio_can_transmit),
    DEFINE_MODULE_SYMBOL(radio_can_receive),
    DEFINE_MODULE_SYMBOL(radio_set_parameter),
    DEFINE_MODULE_SYMBOL(radio_get_parameter),
    DEFINE_MODULE_SYMBOL(radio_transmit),
    DEFINE_MODULE_SYMBOL(radio_get_rssi),
    DEFINE_MODULE_SYMBOL(radio_is_receiving),
    DEFINE_MODULE_SYMBOL(radio_set_antenna),
    DEFINE_MODULE_SYMBOL(radio_get_antenna),
    DEFINE_MODULE_SYMBOL(radio_acquire),
    DEFINE_MODULE_SYMBOL(radio_release),
    DEFINE_MODULE_SYMBOL(radio_get_owner),
    DEFINE_MODULE_SYMBOL(radio_set_region),
    DEFINE_MODULE_SYMBOL(radio_get_region),
    DEFINE_MODULE_SYMBOL(radio_get_region_bands),
    DEFINE_MODULE_SYMBOL(radio_region_to_string),
    DEFINE_MODULE_SYMBOL(radio_region_from_string),
    DEFINE_MODULE_SYMBOL(radio_state_event_channel),
    DEFINE_MODULE_SYMBOL(radio_rx_event_channel),
    DEFINE_MODULE_SYMBOL(radio_tx_event_channel),
    DEFINE_MODULE_SYMBOL(radio_state_event_subscribe),
    DEFINE_MODULE_SYMBOL(radio_state_event_unsubscribe),
    DEFINE_MODULE_SYMBOL(radio_state_event_poll),
    DEFINE_MODULE_SYMBOL(radio_rx_event_subscribe),
    DEFINE_MODULE_SYMBOL(radio_rx_event_unsubscribe),
    DEFINE_MODULE_SYMBOL(radio_rx_event_poll),
    DEFINE_MODULE_SYMBOL(radio_tx_event_subscribe),
    DEFINE_MODULE_SYMBOL(radio_tx_event_unsubscribe),
    DEFINE_MODULE_SYMBOL(radio_tx_event_poll),
    DEFINE_MODULE_SYMBOL(RADIO_TYPE),
    // drivers/usb_host
    DEFINE_MODULE_SYMBOL(usb_host_is_class_supported),
    DEFINE_MODULE_SYMBOL(usb_host_is_class_enabled),
    DEFINE_MODULE_SYMBOL(usb_host_set_class_enabled),
    DEFINE_MODULE_SYMBOL(USB_HOST_TYPE),
    // drivers/usb_host_device
    DEFINE_MODULE_SYMBOL(usb_descriptor_next),
    DEFINE_MODULE_SYMBOL(usb_host_device_add_start),
    DEFINE_MODULE_SYMBOL(usb_host_device_receive),
    DEFINE_MODULE_SYMBOL(usb_host_device_data_lost),
    DEFINE_MODULE_SYMBOL(usb_host_device_is_interface_bound),
    DEFINE_MODULE_SYMBOL(usb_host_device_rescan),
    DEFINE_MODULE_SYMBOL(usb_host_get_info),
    DEFINE_MODULE_SYMBOL(usb_host_get_interface),
    DEFINE_MODULE_SYMBOL(usb_host_get_configuration_descriptor),
    DEFINE_MODULE_SYMBOL(usb_host_find_interface),
    DEFINE_MODULE_SYMBOL(usb_host_find_endpoint),
    DEFINE_MODULE_SYMBOL(usb_host_control_transfer),
    DEFINE_MODULE_SYMBOL(usb_host_get_string),
    DEFINE_MODULE_SYMBOL(usb_host_claim_interface),
    DEFINE_MODULE_SYMBOL(usb_host_release_interface),
    DEFINE_MODULE_SYMBOL(usb_host_transfer),
    DEFINE_MODULE_SYMBOL(usb_host_endpoint_listen),
    DEFINE_MODULE_SYMBOL(usb_host_clear_halt),
    DEFINE_MODULE_SYMBOL(USB_HOST_DEVICE_TYPE),
    DEFINE_MODULE_SYMBOL(USB_HOST_INTERFACE_TYPE),
    // drivers/usb_host_msc
    DEFINE_MODULE_SYMBOL(usb_msc_eject),
    DEFINE_MODULE_SYMBOL(USB_HOST_MSC_TYPE),
    // drivers/usb_device_controller
    DEFINE_MODULE_SYMBOL(usb_device_controller_get),
    DEFINE_MODULE_SYMBOL(usb_device_controller_begin_claim),
    DEFINE_MODULE_SYMBOL(usb_device_controller_allocate_interfaces),
    DEFINE_MODULE_SYMBOL(usb_device_controller_claim),
    DEFINE_MODULE_SYMBOL(usb_device_controller_release),
    DEFINE_MODULE_SYMBOL(usb_device_controller_get_active_class),
    DEFINE_MODULE_SYMBOL(usb_device_controller_is_cdc_enabled),
    DEFINE_MODULE_SYMBOL(USB_DEVICE_CONTROLLER_TYPE),
    // drivers/usb_hid_device
    DEFINE_MODULE_SYMBOL(usb_hid_device_get),
    DEFINE_MODULE_SYMBOL(usb_hid_device_start),
    DEFINE_MODULE_SYMBOL(usb_hid_device_stop),
    DEFINE_MODULE_SYMBOL(usb_hid_device_set_name),
    DEFINE_MODULE_SYMBOL(usb_hid_device_send_keyboard),
    DEFINE_MODULE_SYMBOL(usb_hid_device_send_consumer),
    DEFINE_MODULE_SYMBOL(usb_hid_device_send_mouse),
    DEFINE_MODULE_SYMBOL(usb_hid_device_send_gamepad),
    DEFINE_MODULE_SYMBOL(usb_hid_device_is_connected),
    DEFINE_MODULE_SYMBOL(USB_HID_DEVICE_TYPE),
    // drivers/usb_msc_device
    DEFINE_MODULE_SYMBOL(usb_msc_device_get),
    DEFINE_MODULE_SYMBOL(usb_msc_device_start),
    DEFINE_MODULE_SYMBOL(usb_msc_device_stop),
    DEFINE_MODULE_SYMBOL(usb_msc_device_is_connected),
    DEFINE_MODULE_SYMBOL(USB_MSC_DEVICE_TYPE),
    // drivers/usb_midi_device
    DEFINE_MODULE_SYMBOL(usb_midi_device_get),
    DEFINE_MODULE_SYMBOL(usb_midi_device_start),
    DEFINE_MODULE_SYMBOL(usb_midi_device_stop),
    DEFINE_MODULE_SYMBOL(usb_midi_device_set_name),
    DEFINE_MODULE_SYMBOL(usb_midi_device_send),
    DEFINE_MODULE_SYMBOL(usb_midi_device_is_connected),
    DEFINE_MODULE_SYMBOL(USB_MIDI_DEVICE_TYPE),
    // file_ops
    DEFINE_MODULE_SYMBOL(file_ops_subscribe),
    DEFINE_MODULE_SYMBOL(file_ops_tag),
    DEFINE_MODULE_SYMBOL(file_ops_unsubscribe),
    DEFINE_MODULE_SYMBOL(file_ops_queue),
    DEFINE_MODULE_SYMBOL(file_ops_run),
    DEFINE_MODULE_SYMBOL(file_ops_poll),
    DEFINE_MODULE_SYMBOL(file_ops_await),
    // kernel_worker
    DEFINE_MODULE_SYMBOL(kernel_worker_queue),
    DEFINE_MODULE_SYMBOL(kernel_worker_is_current),
    // concurrent/dispatcher
    DEFINE_MODULE_SYMBOL(dispatcher_alloc),
    DEFINE_MODULE_SYMBOL(dispatcher_free),
    DEFINE_MODULE_SYMBOL(dispatcher_dispatch_timed),
    DEFINE_MODULE_SYMBOL(dispatcher_consume_timed),
    // concurrent/event_group
    DEFINE_MODULE_SYMBOL(event_group_set),
    DEFINE_MODULE_SYMBOL(event_group_clear),
    DEFINE_MODULE_SYMBOL(event_group_get),
    DEFINE_MODULE_SYMBOL(event_group_wait),
    // concurrent/task_event_group
    DEFINE_MODULE_SYMBOL(task_event_group_construct),
    DEFINE_MODULE_SYMBOL(task_event_group_destruct),
    DEFINE_MODULE_SYMBOL(task_event_group_claim_bit),
    DEFINE_MODULE_SYMBOL(task_event_group_release_bit),
    DEFINE_MODULE_SYMBOL(task_event_group_signal),
    DEFINE_MODULE_SYMBOL(task_event_group_wait),
    DEFINE_MODULE_SYMBOL(task_event_group_wait_any),
    // concurrent/thread
    DEFINE_MODULE_SYMBOL(thread_alloc),
    DEFINE_MODULE_SYMBOL(thread_alloc_full),
    DEFINE_MODULE_SYMBOL(thread_free),
    DEFINE_MODULE_SYMBOL(thread_set_name),
    DEFINE_MODULE_SYMBOL(thread_set_stack_size),
    DEFINE_MODULE_SYMBOL(thread_set_stack_external),
    DEFINE_MODULE_SYMBOL(thread_set_affinity),
    DEFINE_MODULE_SYMBOL(thread_set_main_function),
    DEFINE_MODULE_SYMBOL(thread_set_priority),
    DEFINE_MODULE_SYMBOL(thread_set_state_callback),
    DEFINE_MODULE_SYMBOL(thread_get_state),
    DEFINE_MODULE_SYMBOL(thread_start),
    DEFINE_MODULE_SYMBOL(thread_join),
    DEFINE_MODULE_SYMBOL(thread_get_task_handle),
    DEFINE_MODULE_SYMBOL(thread_get_return_code),
    DEFINE_MODULE_SYMBOL(thread_get_stack_space),
    DEFINE_MODULE_SYMBOL(thread_get_current),
    // concurrent/timer
    DEFINE_MODULE_SYMBOL(timer_alloc),
    DEFINE_MODULE_SYMBOL(timer_free),
    DEFINE_MODULE_SYMBOL(timer_start),
    DEFINE_MODULE_SYMBOL(timer_stop),
    DEFINE_MODULE_SYMBOL(timer_reset_with_interval),
    DEFINE_MODULE_SYMBOL(timer_set_interval_from_callback),
    DEFINE_MODULE_SYMBOL(timer_reset),
    DEFINE_MODULE_SYMBOL(timer_is_running),
    DEFINE_MODULE_SYMBOL(timer_get_expiry_time),
    DEFINE_MODULE_SYMBOL(timer_set_pending_callback),
    // error
    DEFINE_MODULE_SYMBOL(error_to_string),
    // check
    DEFINE_MODULE_SYMBOL(__crash),
    DEFINE_MODULE_SYMBOL(__check_failed),
    // log
#ifndef ESP_PLATFORM
    DEFINE_MODULE_SYMBOL(log_generic),
#endif
    // module
    DEFINE_MODULE_SYMBOL(module_construct),
    DEFINE_MODULE_SYMBOL(module_destruct),
    DEFINE_MODULE_SYMBOL(module_add),
    DEFINE_MODULE_SYMBOL(module_remove),
    DEFINE_MODULE_SYMBOL(module_construct_add_start),
    DEFINE_MODULE_SYMBOL(module_start),
    DEFINE_MODULE_SYMBOL(module_stop),
    DEFINE_MODULE_SYMBOL(module_is_started),
    DEFINE_MODULE_SYMBOL(module_is_external),
    DEFINE_MODULE_SYMBOL(module_set_external),
    DEFINE_MODULE_SYMBOL(module_resolve_symbol),
    DEFINE_MODULE_SYMBOL(module_resolve_symbol_global),
    DEFINE_MODULE_SYMBOL(module_resolve_symbol_global_get),
    DEFINE_MODULE_SYMBOL(module_resolve_symbol_global_get_code),
    DEFINE_MODULE_SYMBOL(module_get),
    DEFINE_MODULE_SYMBOL(module_put),
    DEFINE_MODULE_SYMBOL(module_get_code),
    DEFINE_MODULE_SYMBOL(module_put_code),
    // bundle
    DEFINE_MODULE_SYMBOL(bundle_alloc),
    DEFINE_MODULE_SYMBOL(bundle_clone),
    DEFINE_MODULE_SYMBOL(bundle_free),
    DEFINE_MODULE_SYMBOL(bundle_get_bool),
    DEFINE_MODULE_SYMBOL(bundle_get_int32),
    DEFINE_MODULE_SYMBOL(bundle_get_int64),
    DEFINE_MODULE_SYMBOL(bundle_get_string),
    DEFINE_MODULE_SYMBOL(bundle_has_bool),
    DEFINE_MODULE_SYMBOL(bundle_has_int32),
    DEFINE_MODULE_SYMBOL(bundle_has_int64),
    DEFINE_MODULE_SYMBOL(bundle_has_string),
    DEFINE_MODULE_SYMBOL(bundle_opt_bool),
    DEFINE_MODULE_SYMBOL(bundle_opt_int32),
    DEFINE_MODULE_SYMBOL(bundle_opt_int64),
    DEFINE_MODULE_SYMBOL(bundle_opt_string),
    DEFINE_MODULE_SYMBOL(bundle_put_bool),
    DEFINE_MODULE_SYMBOL(bundle_put_int32),
    DEFINE_MODULE_SYMBOL(bundle_put_int64),
    DEFINE_MODULE_SYMBOL(bundle_put_string),
    // preferences
    DEFINE_MODULE_SYMBOL(preferences_open),
    DEFINE_MODULE_SYMBOL(preferences_close),
    DEFINE_MODULE_SYMBOL(preferences_has_bool),
    DEFINE_MODULE_SYMBOL(preferences_has_int32),
    DEFINE_MODULE_SYMBOL(preferences_has_int64),
    DEFINE_MODULE_SYMBOL(preferences_has_string),
    DEFINE_MODULE_SYMBOL(preferences_opt_bool),
    DEFINE_MODULE_SYMBOL(preferences_opt_int32),
    DEFINE_MODULE_SYMBOL(preferences_opt_int64),
    DEFINE_MODULE_SYMBOL(preferences_opt_string),
    DEFINE_MODULE_SYMBOL(preferences_put_bool),
    DEFINE_MODULE_SYMBOL(preferences_put_int32),
    DEFINE_MODULE_SYMBOL(preferences_put_int64),
    DEFINE_MODULE_SYMBOL(preferences_put_string),
    DEFINE_MODULE_SYMBOL(preferences_remove),
    // properties_file
    DEFINE_MODULE_SYMBOL(properties_file_exists),
    DEFINE_MODULE_SYMBOL(properties_file_open),
    DEFINE_MODULE_SYMBOL(properties_file_close),
    DEFINE_MODULE_SYMBOL(properties_file_discard),
    DEFINE_MODULE_SYMBOL(properties_file_has),
    DEFINE_MODULE_SYMBOL(properties_file_get),
    DEFINE_MODULE_SYMBOL(properties_file_set),
    DEFINE_MODULE_SYMBOL(properties_file_remove),
    DEFINE_MODULE_SYMBOL(properties_file_for_each),
    // radio_settings
    DEFINE_MODULE_SYMBOL(radio_settings_load_region),
    DEFINE_MODULE_SYMBOL(radio_settings_save_region),
    DEFINE_MODULE_SYMBOL(radio_settings_apply_region),
    // utf8
    DEFINE_MODULE_SYMBOL(utf8_next),
    // terminator
    MODULE_SYMBOL_TERMINATOR,
};
