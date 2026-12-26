#pragma once
#include "boards/board_config.hpp"
#include "boards/reserved_pin.hpp"
#include "driver/gpio.h"
#include <cstddef>

namespace Board {

// Compile-time check used to catch a Kconfig pin (I2C0 on a custom board, ...) colliding with a pin already reserved elsewhere. GPIO_NUM_NC never conflicts.
template <size_t N>
constexpr bool pin_in_list(gpio_num_t pin, const ReservedPin (&list)[N]) {
    if (pin == GPIO_NUM_NC) return false;
    for (const ReservedPin& entry : list) {
        if (entry.pin == pin) return true;
    }
    return false;
}

// Name of the board constant (e.g. "PIN_AUDIO_PA") that claims `pin`, or nullptr.
template <size_t N>
constexpr const char* reserved_pin_name(gpio_num_t pin, const ReservedPin (&list)[N]) {
    if (pin == GPIO_NUM_NC) return nullptr;
    for (const ReservedPin& entry : list) {
        if (entry.pin == pin) return entry.name;
    }
    return nullptr;
}

// Who owns a pin (see BOARD_ASSERT_PIN_NOT_BOARD below).
enum class PinOwner { None, BoardReserved, UsbDevice, I2c0 };

constexpr PinOwner pin_owner(gpio_num_t pin) {
    if (pin == GPIO_NUM_NC) return PinOwner::None;
    if (pin_in_list(pin, CurrentBoard::RESERVED_PINS)) return PinOwner::BoardReserved;
#if defined(CONFIG_APP_ENABLE_USB_DEVICE)
    if (pin == GPIO_NUM_24 || pin == GPIO_NUM_25) return PinOwner::UsbDevice;
#endif
#if defined(CONFIG_APP_ENABLE_I2C0)
    if (pin == static_cast<gpio_num_t>(CONFIG_I2C0_PIN_SDA) ||
        pin == static_cast<gpio_num_t>(CONFIG_I2C0_PIN_SCL)) return PinOwner::I2c0;
#endif
    return PinOwner::None;
}

// Owner considering only the board's own RESERVED_PINS list (for features whose pins may
// legitimately share with the I2C/USB claims that pin_owner() also checks).
constexpr PinOwner board_pin_owner(gpio_num_t pin) {
    return pin_in_list(pin, CurrentBoard::RESERVED_PINS) ? PinOwner::BoardReserved : PinOwner::None;
}

// Canonical "is this GPIO already claimed by the current board or its I2C0 bus" check. Add-on
// hardware is configured at runtime and checked on top of this (features/io/hardware_settings.hpp,
// features/io/gpio_manager.hpp).
constexpr bool is_pin_reserved(gpio_num_t pin) {
    return pin_owner(pin) != PinOwner::None;
}

constexpr const char* pin_owner_text(PinOwner owner) {
    switch (owner) {
        case PinOwner::BoardReserved: return "the board pin ";
        case PinOwner::UsbDevice:  return "the USB device (GPIO24/25; disable APP_ENABLE_USB_DEVICE or use another pin)";
        case PinOwner::I2c0:       return "I2C0 (Kconfig I2C0_PIN_SDA / I2C0_PIN_SCL)";
        default:                   return "nothing";
    }
}

// Fixed-size string usable as a C++26 static_assert message (needs data() and size()).
struct PinMessage {
    char text[256] = {};
    size_t length = 0;
    constexpr const char* data() const { return text; }
    constexpr size_t size() const { return length; }
    constexpr void add(const char* s) {
        while (*s && length < sizeof(text) - 1) text[length++] = *s++;
    }
    constexpr void add(int v) {
        if (v < 0) { add("-"); v = -v; }
        char digits[12] = {};
        int n = 0;
        do { digits[n++] = static_cast<char>('0' + v % 10); v /= 10; } while (v != 0);
        while (n > 0) {
            const char c = digits[--n];
            if (length < sizeof(text) - 1) text[length++] = c;
        }
    }
};

constexpr PinMessage pin_conflict_message(const char* option, int pin, PinOwner owner) {
    PinMessage m;
    m.add("PIN CONFLICT: ");
    m.add(option);
    m.add(" = GPIO");
    m.add(pin);
    m.add(" is already used by ");
    m.add(pin_owner_text(owner));
    if (owner == PinOwner::BoardReserved) {
        const char* name = reserved_pin_name(static_cast<gpio_num_t>(pin), CurrentBoard::RESERVED_PINS);
        m.add(name != nullptr ? name : "?");
        m.add(" (RESERVED_PINS in main/boards/<board>.hpp)");
    }
    return m;
}

} // namespace Board

// Compile-time "not a board pin" check. On failure the compiler prints one line, e.g.
//   static assertion failed: PIN CONFLICT: I2C0_PIN_SDA = GPIO53 is already used by the board pin PIN_AUDIO_PA (...)
#define BOARD_ASSERT_PIN_NOT_BOARD(pin) \
    static_assert(Board::board_pin_owner(static_cast<gpio_num_t>(pin)) == Board::PinOwner::None, \
                  Board::pin_conflict_message(#pin, static_cast<int>(pin), \
                                              Board::board_pin_owner(static_cast<gpio_num_t>(pin))))
