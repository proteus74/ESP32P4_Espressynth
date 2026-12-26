#pragma once
#include "audio/engine/GpioSettings.h"
#include "boards/pin_utils.hpp"
#include "driver/gpio.h"
#include "esp_log.h"
#include "features/io/hardware_settings.hpp"

// Applies the user-configured GPIO pin table (GpioSettings.h) via gpio_config(), and gives
// DigitalInNode.h/DigitalOutNode.h direct render()-time access to the pins. Unlike
// i2c_bus_manager.hpp, there is no task/mailbox here: gpio_get_level()/gpio_set_level() are
// register reads/writes (~100ns), not bus transactions, so nothing is gained by amortizing
// them across a scheduler task - render() just calls them directly, once per block.
namespace Feature::IO {

// Whether `pin` is taken and must not be picked in the GPIO or LED string settings: the board's own
// pins plus those of the panel elements and of the add-on hardware, both running now and saved for the next boot.
inline bool is_pin_reserved_for_gpio_settings(gpio_num_t pin) {
    return Board::is_pin_reserved(pin) || Feature::Hardware::pin_owner(pin) != nullptr || Feature::Panel::uses_pin(pin);
}

// Applies gpio_config() for every entry in gpioSettings() - call once at boot (after
// loadGpioSettingsFromFs()) and again whenever settings are saved from the browser.
// Entries on the board's own pins (display, C6 link, codec) are dropped from the table: a settings
// file from elsewhere must not switch the board's hardware off on every start.
inline void apply_gpio_settings() {
    auto &gs = gpioSettings();
    uint8_t kept = 0;
    for (uint8_t i = 0; i < gs.count; ++i) {
        if (Board::is_pin_reserved(static_cast<gpio_num_t>(gs.entries[i].pin))) {
            ESP_LOGW("GpioSettings", "GPIO%d belongs to the board, entry ignored", gs.entries[i].pin);
            continue;
        }
        gs.entries[kept++] = gs.entries[i];
    }
    gs.count = kept;
    for (uint8_t i = 0; i < gs.count; ++i) {
        const GpioEntry &e = gs.entries[i];
        if (e.pin < 0 || !GPIO_IS_VALID_GPIO(static_cast<gpio_num_t>(e.pin))) continue;
        // Never reconfigure a pin that running add-on hardware (I2S, I2C1, ...) drives.
        if (Feature::Hardware::pin_owner(e.pin) != nullptr || Feature::Panel::uses_pin(e.pin)) continue;
        gpio_config_t cfg = {};
        cfg.pin_bit_mask = 1ULL << e.pin;
        cfg.mode = e.direction == GpioDirection::Output ? GPIO_MODE_OUTPUT : GPIO_MODE_INPUT;
        cfg.pull_up_en = (e.direction == GpioDirection::Input && e.pull == GpioPull::Up)
                             ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
        cfg.pull_down_en = (e.direction == GpioDirection::Input && e.pull == GpioPull::Down)
                             ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;
        cfg.intr_type = GPIO_INTR_DISABLE; // no edge-triggered use here - see file comment
        gpio_config(&cfg);
    }
}

// Render-task-side accessors for DigitalInNode.h/DigitalOutNode.h. Deliberately not cached
// anywhere - see file comment.
inline bool gpio_read_level(int8_t pin) {
    if (pin < 0 || !GPIO_IS_VALID_GPIO(static_cast<gpio_num_t>(pin))) return false;
    return gpio_get_level(static_cast<gpio_num_t>(pin)) != 0;
}
inline void gpio_write_level(int8_t pin, bool level) {
    if (pin < 0 || !GPIO_IS_VALID_GPIO(static_cast<gpio_num_t>(pin))) return;
    gpio_set_level(static_cast<gpio_num_t>(pin), level ? 1 : 0);
}

} // namespace Feature::IO
