#pragma once

#include <tactility/device.h>
#include <tactility/drivers/keyboard.h>

#include <tactility/freertos/freertos.h>
#include <tactility/std/vector.hpp>

/** Tracks every KEYBOARD_TYPE device, re-scanning at most once a second so a USB keyboard
 * plugged/unplugged after the terminal starts is picked up without restarting the app. */
class KeyboardInput {
public:
    using KeyHandler = bool (*)(unsigned int key, bool ctrl, bool alt, void* context);

    KeyboardInput();
    ~KeyboardInput();

    bool empty() const { return devices_.empty(); }

    /** @return true if onKey returned true for any key read */
    bool pump(KeyHandler onKey, void* context);

    /**
     * While exclusive, LVGL's own indevs for these keyboards are disabled, since they would
     * otherwise consume keys from the same devices. No effect while LVGL is not running.
     * They stay disabled until the instance that disabled them last is no longer exclusive.
     */
    void setExclusive(bool exclusive);

private:
    static constexpr uint32_t REFRESH_INTERVAL_MS = 1000;

    /** Keyboards may keep reporting a held key as pressed, so a key only counts on its press edge */
    struct Keyboard {
        static constexpr size_t HELD_CAPACITY = 8;

        Device* device;
        uint32_t held[HELD_CAPACITY] = {};
        size_t heldCount = 0;

        bool isHeld(uint32_t key) const;
        void addHeld(uint32_t key);
        void removeHeld(uint32_t key);
        void clearHeld() { heldCount = 0; }
    };

    static bool collect(Device* device, void* context);

    void refresh();
    void rescan();
    void applyExclusive();
    void awaitKeyRelease();

    tt::std::vector<Keyboard> devices_;
    TickType_t lastRefresh_ = 0;
    bool exclusive_ = false;
};
