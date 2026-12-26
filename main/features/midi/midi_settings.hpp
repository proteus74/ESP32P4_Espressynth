#pragma once

#include <atomic>
#include <cstdint>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "features/io/deferred_save.hpp"
#include "nvs.h"
#include "sdkconfig.h"

/// Device-wide MIDI switches (Settings > MIDI & Clock in the browser, the same page on the display). One bit each,
/// all off on a new device, stored in NVS.
namespace Feature::Midi {

enum Flag : uint8_t {
    kComputerPort = 1 << 0,  // the USB port is MIDI for a computer instead of console and flashing; after a restart
    kExternalClock = 1 << 1, // tempo, start and stop come from incoming MIDI clock
    kSendClock = 1 << 2,
    kSendPlayed = 1 << 3, // notes of the play page, the pads and the browser keyboard
    kThru = 1 << 4,
    kCcFeedback = 1 << 5, // values of learned controls back to the controllers
    kProgramChange = 1 << 6, // Program Change selects the preset with that number (features/synth/program_table.hpp)
    kBlePeripheral = 1 << 7, // other devices can connect over Bluetooth MIDI (features/ble/ble_midi_peripheral.hpp)
};
constexpr uint8_t kAllFlags = 0xFF;

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_MIDI)
constexpr bool kHasComputerPort = true;
#else
constexpr bool kHasComputerPort = false;
#endif

namespace detail {
inline std::atomic<uint8_t> s_flags{0};
inline std::atomic<uint8_t> s_program_channel{0}; // 0 = all, else 1..16
inline std::atomic<bool> s_dirty{false};
inline bool s_computer_port_active = false; // what this start uses
// Survives esp_restart(), random after power-on.
RTC_NOINIT_ATTR inline uint32_t s_console_once;
constexpr uint32_t kConsoleOnce = 0x434F4E31;
constexpr const char *kNamespace = "midi", *kKey = "flags", *kChannelKey = "pcChannel";
} // namespace detail

inline uint8_t flags() { return detail::s_flags.load(std::memory_order_relaxed); }
inline bool enabled(Flag flag) { return (flags() & flag) != 0; }
inline bool computer_port_active() { return detail::s_computer_port_active; }

/** @brief Changes the switches in `mask`. Works at once except the USB port; written in the next output pause. */
inline void set_flags(uint8_t mask, uint8_t values) {
    if (!kHasComputerPort) mask &= static_cast<uint8_t>(~kComputerPort);
    mask &= kAllFlags;
    uint8_t before = flags();
    while (!detail::s_flags.compare_exchange_weak(before, static_cast<uint8_t>((before & ~mask) | (values & mask)))) {}
    if (((before ^ values) & mask) != 0) detail::s_dirty.store(true);
}

inline int program_channel() { return detail::s_program_channel.load(std::memory_order_relaxed); }

/** @brief Channel for Program Change: 0 = all, else 1..16. */
inline void set_program_channel(int channel) {
    if (channel < 0 || channel > 16) return;
    if (detail::s_program_channel.exchange(static_cast<uint8_t>(channel)) != channel) detail::s_dirty.store(true);
}

/** @brief True if a Program Change on this channel (0..15) selects a preset. */
inline bool program_change_for(uint8_t channel) {
    return enabled(kProgramChange) && (program_channel() == 0 || program_channel() == channel + 1);
}

inline void save_if_changed() {
    Feature::DeferredSave::run(); // the other settings that wait for the same moments
    if (!detail::s_dirty.exchange(false)) return;
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(detail::kNamespace, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, detail::kKey, flags());
        if (err == ESP_OK) err = nvs_set_u8(nvs, detail::kChannelKey, static_cast<uint8_t>(program_channel()));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) ESP_LOGE("Midi", "Saving the MIDI settings failed: %s", esp_err_to_name(err));
}

/** @brief Call once at boot, after NVS and before the USB port is set up. */
inline void load() {
    nvs_handle_t nvs = 0;
    uint8_t stored = 0, channel = 0;
    if (nvs_open(detail::kNamespace, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, detail::kKey, &stored); // stays 0 when never saved
        nvs_get_u8(nvs, detail::kChannelKey, &channel);
        nvs_close(nvs);
    }
    if (!kHasComputerPort) stored &= static_cast<uint8_t>(~kComputerPort);
    detail::s_flags.store(stored & kAllFlags);
    detail::s_program_channel.store(channel <= 16 ? channel : 0);
    detail::s_computer_port_active = (stored & kComputerPort) != 0 && detail::s_console_once != detail::kConsoleOnce;
    detail::s_console_once = 0;
}

/**
 * @brief Restarts with the USB port as console, for this one start. Flashing works as usual then, and the restart
 *        after it brings the MIDI port back. (The ROM loader would do as well, but only power-off ends it.)
 */
[[noreturn]] inline void restart_for_flashing() {
    detail::s_console_once = detail::kConsoleOnce;
    esp_restart();
}

} // namespace Feature::Midi
