#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "audio/engine/GpioSettings.h"
#include "boards/board_config.hpp"
#include "boards/pin_utils.hpp"
#include "cJSON.h"
#include "driver/gpio.h"
#include "features/panel/panel_settings.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

// Add-on hardware (I2C1, one audio chip, PDM microphone, I2C CV modules), wired by the user
// and configured in the web UI (Settings -> Hardware -> Audio & I2C). Every driver is always
// compiled in; what runs is decided here, once, at boot.
//
// Two copies exist: active() is what this boot runs with and never changes afterwards, saved() is
// what the next boot will use. Stored in NVS, not LittleFS, so a firmware update from the website
// (which replaces the LittleFS partition) keeps the wiring.
//
// Hardware soldered to a board is not configurable: with_fixed_hardware() forces it on.
namespace Feature::Hardware {

struct I2c1Settings {
    bool enabled = false;
    int sda = -1;
    int scl = -1;
    uint32_t hz = 50000; // jumper-wired codecs miss writes at higher speeds
};
enum class AudioChip : uint8_t {
    None,
    I2s,    // any output without registers: PCM5102, MAX98357A, NS4168, ...
    Wm8960,
    Es8388,
};
// The audio chip wired by the user (features/audio/external_audio.hpp). Which fields a type uses is
// decided in detail::claims().
struct AudioChipSettings {
    AudioChip type = AudioChip::None;
    int i2c_port = 0;
    int address = 0x10; // ES8388: 0x10 or 0x11, depending on its CE pin
    int bclk = -1;
    int lrck = -1;
    int dout = -1;
    int din = -1;    // -1 = playback only
    int mclk = -1;   // WM8960: -1 = the module has a 24 MHz oscillator of its own
    int enable = -1; // active high: NS4168 CTRL, MAX98357A SD, PCM5102 XSMT, amp of a codec board
    int button = -1; // -1 = no button
};
struct PdmMicSettings {
    bool enabled = false;
    int clk = -1;
    int din = -1;
    int gain = 8; // digital, 1-64: a bare MEMS mic is quiet
};
// MIDI sockets (DIN or TRS) on a UART, 31250 baud (features/midi/uart_midi.hpp). The input needs an optocoupler.
struct UartMidiSettings {
    bool enabled = false;
    int rx = -1; // -1 = no MIDI IN
    int tx = -1; // -1 = no MIDI OUT
};
struct Settings {
    I2c1Settings i2c1;
    AudioChipSettings audio_chip;
    PdmMicSettings pdm_mic;
    UartMidiSettings uart_midi;
    bool ads1115 = false;      // DFRobot CV module
    bool ads1115_pots = false; // plain ADS1115 module with pots (features/panel); same addresses, so never both
    bool gp8413 = false;
};

#if defined(CONFIG_BOARD_CROWPANEL_5INCH)
constexpr bool kBuiltInSpeaker = true; // speaker_manager.hpp
constexpr bool kPdmMicFixed = true;
#else
constexpr bool kBuiltInSpeaker = false;
constexpr bool kPdmMicFixed = false;
#endif

/** @brief Name of a chip in JSON and as NVS key. */
constexpr const char *audio_chip_name(AudioChip chip) {
    switch (chip) {
        case AudioChip::I2s:    return "i2s";
        case AudioChip::Wm8960: return "wm8960";
        case AudioChip::Es8388: return "es8388";
        case AudioChip::None:   break;
    }
    return "none";
}

namespace detail {
constexpr const char *kTag = "HardwareSettings";
constexpr const char *kNvsNamespace = "addon_hw";
constexpr const char *kNvsKey = "json";
constexpr int kI2sPorts = 3;

inline Settings with_fixed_hardware(Settings s) {
#if defined(CONFIG_BOARD_CROWPANEL_5INCH)
    s.pdm_mic = {true, CurrentBoard::PIN_PDM_MIC_CLK, CurrentBoard::PIN_PDM_MIC_DIN, 8};
#endif
    return s;
}

inline Settings s_active = with_fixed_hardware({});
inline Settings s_saved = with_fixed_hardware({});
inline bool s_skipped = false;

struct Claim {
    int pin;
    const char *device;
    const char *signal;
    bool output;
    bool required;
    bool fixed;
};
constexpr int kMaxClaims = 12;

// Every pin the enabled devices of `s` use, unset optional ones included.
inline int claims(const Settings &s, Claim (&out)[kMaxClaims]) {
    int n = 0;
    if (s.i2c1.enabled) {
        out[n++] = {s.i2c1.sda, "I2C1", "SDA", true, true, false};
        out[n++] = {s.i2c1.scl, "I2C1", "SCL", true, true, false};
    }
    const AudioChipSettings &chip = s.audio_chip;
    if (chip.type != AudioChip::None) {
        const char *name = chip.type == AudioChip::Wm8960   ? "WM8960"
                           : chip.type == AudioChip::Es8388 ? "ES8388"
                                                            : "I2S DAC";
        out[n++] = {chip.bclk, name, "BCLK", true, true, false};
        out[n++] = {chip.lrck, name, "LRCLK", true, true, false};
        out[n++] = {chip.dout, name, "DOUT", true, true, false};
        if (chip.type != AudioChip::I2s) {
            out[n++] = {chip.din, name, "DIN", false, false, false};
            out[n++] = {chip.mclk, name, "MCLK", true, chip.type == AudioChip::Es8388, false};
        }
        if (chip.type != AudioChip::Wm8960) out[n++] = {chip.enable, name, "enable", true, false, false};
        if (chip.type == AudioChip::Wm8960) out[n++] = {chip.button, name, "button", false, false, false};
    }
    if (s.pdm_mic.enabled) {
        out[n++] = {s.pdm_mic.clk, "PDM microphone", "CLK", true, true, kPdmMicFixed};
        out[n++] = {s.pdm_mic.din, "PDM microphone", "DATA", false, true, kPdmMicFixed};
    }
    if (s.uart_midi.enabled) {
        out[n++] = {s.uart_midi.rx, "MIDI sockets", "IN", false, false, false};
        out[n++] = {s.uart_midi.tx, "MIDI sockets", "OUT", true, false, false};
    }
    return n;
}

inline const char *claiming_device(const Settings &s, int pin) {
    Claim c[kMaxClaims];
    const int n = claims(s, c);
    for (int i = 0; i < n; ++i) {
        if (c[i].pin == pin) return c[i].device;
    }
    return nullptr;
}

inline int json_int(const cJSON *obj, const char *key, int fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(item) ? item->valueint : fallback;
}
inline bool json_bool(const cJSON *obj, const char *key) {
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(obj, key));
}
} // namespace detail

/** @brief The add-on hardware this boot runs with. */
inline const Settings &active() { return detail::s_active; }
/** @brief What the next boot will use. */
inline const Settings &saved() { return detail::s_saved; }
/** @brief True when a safe start (or invalid settings) left the add-on hardware off. */
inline bool skipped() { return detail::s_skipped; }

/** @brief Add-on device that owns `pin` now or after the next restart, nullptr if none. */
inline const char *pin_owner(int pin) {
    if (pin < 0) return nullptr;
    const char *owner = detail::claiming_device(active(), pin);
    return owner != nullptr ? owner : detail::claiming_device(saved(), pin);
}

/**
 * @brief Who besides the add-on hardware uses `pin`, nullptr if it is free.
 * @param led_pin The WS2812 data pin (led_strip_manager.hpp; passed in to avoid an include cycle).
 * @param panel   false: not counting the panel elements.
 */
inline const char *other_pin_owner(int pin, int led_pin, bool panel = true) {
    if (pin < 0) return nullptr;
    const auto gpio = static_cast<gpio_num_t>(pin);
    switch (Board::pin_owner(gpio)) {
        case Board::PinOwner::BoardReserved: return "the board";
        case Board::PinOwner::UsbDevice:     return "USB device";
        case Board::PinOwner::I2c0:          return "I2C0";
        case Board::PinOwner::None:          break;
    }
#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    // Only matters on a custom board; elsewhere these are board pins already.
    if (pin == CONFIG_ONBOARD_AUDIO_ES8311_PIN_MCLK || pin == CONFIG_ONBOARD_AUDIO_ES8311_PIN_BCLK ||
        pin == CONFIG_ONBOARD_AUDIO_ES8311_PIN_LRCK || pin == CONFIG_ONBOARD_AUDIO_ES8311_PIN_DOUT ||
        pin == CONFIG_ONBOARD_AUDIO_ES8311_PIN_DIN || pin == CONFIG_ONBOARD_AUDIO_ES8311_PIN_PA) return "ES8311";
#endif
#if defined(CONFIG_ESP_CONSOLE_UART_DEFAULT)
    if (pin == 37 || pin == 38) return "serial console";
#endif
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED)
    if (pin == 24 || pin == 25) return "USB serial console";
#endif
    if (Feature::IO::findGpioEntry(static_cast<int8_t>(pin)) != nullptr) return "GPIO settings";
    if (pin == led_pin) return "LED string";
    if (panel && Feature::Panel::uses_pin(pin)) return "the panel (Controls)";
    return nullptr;
}

/** @brief Checks a configuration; on failure writes a message for the user into `error`. */
inline bool validate(const Settings &s, int led_pin, char *error, size_t error_size) {
    detail::Claim c[detail::kMaxClaims];
    const int n = detail::claims(s, c);
    for (int i = 0; i < n; ++i) {
        if (c[i].pin < 0) {
            if (!c[i].required) continue;
            snprintf(error, error_size, "%s: select a pin for %s", c[i].device, c[i].signal);
            return false;
        }
        const bool usable = c[i].pin < SOC_GPIO_PIN_COUNT &&
                            (c[i].output ? GPIO_IS_VALID_OUTPUT_GPIO(c[i].pin) : GPIO_IS_VALID_GPIO(c[i].pin));
        if (!usable) {
            snprintf(error, error_size, "%s %s: GPIO%d cannot be used", c[i].device, c[i].signal, c[i].pin);
            return false;
        }
        const char *owner = c[i].fixed ? nullptr : other_pin_owner(c[i].pin, led_pin);
        if (owner != nullptr) {
            snprintf(error, error_size, "%s %s: GPIO%d is already used by %s", c[i].device, c[i].signal,
                     c[i].pin, owner);
            return false;
        }
        for (int j = 0; j < i; ++j) {
            if (c[j].pin != c[i].pin) continue;
            snprintf(error, error_size, "%s %s: GPIO%d is already used by %s %s", c[i].device, c[i].signal,
                     c[i].pin, c[j].device, c[j].signal);
            return false;
        }
    }
    if (s.uart_midi.enabled && s.uart_midi.rx < 0 && s.uart_midi.tx < 0) {
        snprintf(error, error_size, "MIDI sockets: select a pin for IN or OUT");
        return false;
    }
    const AudioChipSettings &chip = s.audio_chip;
    if (chip.type == AudioChip::Wm8960 || chip.type == AudioChip::Es8388) {
        if (chip.i2c_port == 1 && !s.i2c1.enabled) {
            snprintf(error, error_size, "The audio chip is set to I2C1, but I2C1 is off");
            return false;
        }
#if !defined(CONFIG_APP_ENABLE_I2C0)
        if (chip.i2c_port == 0) {
            snprintf(error, error_size, "The audio chip is set to I2C0, but this firmware has no I2C0");
            return false;
        }
#endif
    }
    int i2s_devices = (chip.type != AudioChip::None ? 1 : 0) + (kBuiltInSpeaker ? 1 : 0) + (s.pdm_mic.enabled ? 1 : 0);
#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    ++i2s_devices;
#endif
    if (i2s_devices > detail::kI2sPorts) {
        snprintf(error, error_size, "Too many audio devices: the ESP32-P4 has %d I2S ports, %d are needed",
                 detail::kI2sPorts, i2s_devices);
        return false;
    }
    return true;
}

struct I2sPorts {
    int es8311 = -1;
    int speaker = -1;
    int audio_chip = -1;
    int pdm_mic = -1;
};

/** @brief I2S port of every enabled device. validate() guarantees that there are enough. */
inline I2sPorts i2s_ports(const Settings &s = active()) {
    bool used[detail::kI2sPorts] = {};
    auto take = [&used](int preferred) {
        for (int i = 0; i < detail::kI2sPorts; ++i) {
            const int port = (preferred + i) % detail::kI2sPorts;
            if (used[port]) continue;
            used[port] = true;
            return port;
        }
        return -1;
    };
    I2sPorts ports;
    if (s.pdm_mic.enabled) ports.pdm_mic = take(0); // PDM RX exists on I2S0 only, so it goes first
#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    ports.es8311 = take(CONFIG_ONBOARD_AUDIO_ES8311_I2S_PORT);
#endif
    if (kBuiltInSpeaker) ports.speaker = take(1);
    if (s.audio_chip.type != AudioChip::None) ports.audio_chip = take(1);
    return ports;
}

/** @brief JSON object of a configuration; the caller owns it. */
inline cJSON *to_json(const Settings &s) {
    cJSON *root = cJSON_CreateObject();
    cJSON *o = cJSON_AddObjectToObject(root, "i2c1");
    cJSON_AddBoolToObject(o, "enabled", s.i2c1.enabled);
    cJSON_AddNumberToObject(o, "sda", s.i2c1.sda);
    cJSON_AddNumberToObject(o, "scl", s.i2c1.scl);
    cJSON_AddNumberToObject(o, "hz", s.i2c1.hz);
    o = cJSON_AddObjectToObject(root, "audioChip");
    cJSON_AddStringToObject(o, "type", audio_chip_name(s.audio_chip.type));
    cJSON_AddNumberToObject(o, "i2cPort", s.audio_chip.i2c_port);
    cJSON_AddNumberToObject(o, "address", s.audio_chip.address);
    cJSON_AddNumberToObject(o, "bclk", s.audio_chip.bclk);
    cJSON_AddNumberToObject(o, "lrck", s.audio_chip.lrck);
    cJSON_AddNumberToObject(o, "dout", s.audio_chip.dout);
    cJSON_AddNumberToObject(o, "din", s.audio_chip.din);
    cJSON_AddNumberToObject(o, "mclk", s.audio_chip.mclk);
    cJSON_AddNumberToObject(o, "enable", s.audio_chip.enable);
    cJSON_AddNumberToObject(o, "button", s.audio_chip.button);
    o = cJSON_AddObjectToObject(root, "pdmMic");
    cJSON_AddBoolToObject(o, "enabled", s.pdm_mic.enabled);
    cJSON_AddNumberToObject(o, "clk", s.pdm_mic.clk);
    cJSON_AddNumberToObject(o, "din", s.pdm_mic.din);
    cJSON_AddNumberToObject(o, "gain", s.pdm_mic.gain);
    o = cJSON_AddObjectToObject(root, "uartMidi");
    cJSON_AddBoolToObject(o, "enabled", s.uart_midi.enabled);
    cJSON_AddNumberToObject(o, "rx", s.uart_midi.rx);
    cJSON_AddNumberToObject(o, "tx", s.uart_midi.tx);
    cJSON_AddBoolToObject(root, "ads1115", s.ads1115);
    cJSON_AddBoolToObject(root, "ads1115Pots", s.ads1115_pots);
    cJSON_AddBoolToObject(root, "gp8413", s.gp8413);
    return root;
}

/** @brief Reads a configuration; missing fields get their defaults, board hardware is forced on. */
inline Settings from_json(const cJSON *root) {
    using detail::json_bool;
    using detail::json_int;
    Settings s;
    const cJSON *o = cJSON_GetObjectItemCaseSensitive(root, "i2c1");
    s.i2c1 = {json_bool(o, "enabled"), json_int(o, "sda", -1), json_int(o, "scl", -1), 50000};
    const int hz = json_int(o, "hz", 50000);
    for (int allowed : {50000, 100000, 200000, 400000, 1000000}) {
        if (hz == allowed) s.i2c1.hz = static_cast<uint32_t>(hz);
    }
    o = cJSON_GetObjectItemCaseSensitive(root, "audioChip");
    AudioChipSettings &chip = s.audio_chip;
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "type"));
    for (AudioChip known : {AudioChip::I2s, AudioChip::Wm8960, AudioChip::Es8388}) {
        if (type != nullptr && strcmp(type, audio_chip_name(known)) == 0) chip.type = known;
    }
    chip.i2c_port = json_int(o, "i2cPort", 0) == 1 ? 1 : 0;
    chip.address = json_int(o, "address", 0x10) == 0x11 ? 0x11 : 0x10;
    chip.bclk = json_int(o, "bclk", -1);
    chip.lrck = json_int(o, "lrck", -1);
    chip.dout = json_int(o, "dout", -1);
    // Pins the selected chip does not use are dropped: the driver would otherwise claim them unchecked.
    const bool codec = chip.type == AudioChip::Wm8960 || chip.type == AudioChip::Es8388;
    chip.din = codec ? json_int(o, "din", -1) : -1;
    chip.mclk = codec ? json_int(o, "mclk", -1) : -1;
    chip.enable = chip.type != AudioChip::Wm8960 ? json_int(o, "enable", -1) : -1;
    chip.button = chip.type == AudioChip::Wm8960 ? json_int(o, "button", -1) : -1;
    o = cJSON_GetObjectItemCaseSensitive(root, "pdmMic");
    const int gain = json_int(o, "gain", 8);
    s.pdm_mic = {json_bool(o, "enabled"), json_int(o, "clk", -1), json_int(o, "din", -1),
                 gain < 1 ? 1 : gain > 64 ? 64 : gain};
    o = cJSON_GetObjectItemCaseSensitive(root, "uartMidi");
    s.uart_midi = {json_bool(o, "enabled"), json_int(o, "rx", -1), json_int(o, "tx", -1)};
    s.ads1115 = json_bool(root, "ads1115");
    s.ads1115_pots = !s.ads1115 && json_bool(root, "ads1115Pots");
    s.gp8413 = json_bool(root, "gp8413");
    return detail::with_fixed_hardware(s);
}

inline bool same(const Settings &a, const Settings &b) {
    cJSON *ja = to_json(a);
    cJSON *jb = to_json(b);
    const bool equal = cJSON_Compare(ja, jb, true);
    cJSON_Delete(ja);
    cJSON_Delete(jb);
    return equal;
}

/** @brief Stores a validated configuration for the next boot. */
inline esp_err_t save(const Settings &s) {
    cJSON *root = to_json(s);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) return ESP_ERR_NO_MEM;
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(detail::kNvsNamespace, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, detail::kNvsKey, json);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    cJSON_free(json);
    if (err == ESP_OK) detail::s_saved = s;
    return err;
}

/**
 * @brief Loads the stored configuration. Call once at boot, after NVS and before any add-on driver.
 * @param use_it false in a safe start: the add-on hardware stays off for this boot, the stored
 *               values are kept so that they can be corrected in the web UI.
 */
inline void load(bool use_it) {
    nvs_handle_t nvs = 0;
    if (nvs_open(detail::kNvsNamespace, NVS_READONLY, &nvs) != ESP_OK) return; // never saved
    size_t len = 768;
    char *json = static_cast<char *>(cJSON_malloc(len));
    if (json == nullptr) {
        nvs_close(nvs);
        return;
    }
    const esp_err_t err = nvs_get_str(nvs, detail::kNvsKey, json, &len);
    nvs_close(nvs);
    cJSON *root = err == ESP_OK ? cJSON_Parse(json) : nullptr;
    cJSON_free(json);
    if (root == nullptr) return;
    detail::s_saved = from_json(root);
    cJSON_Delete(root);

    char error[128];
    if (!use_it) {
        detail::s_skipped = true;
        ESP_LOGW(detail::kTag, "Safe start: add-on hardware stays off");
    } else if (!validate(detail::s_saved, -1, error, sizeof(error))) {
        // Possible after a firmware for another board was flashed.
        detail::s_skipped = true;
        ESP_LOGE(detail::kTag, "Add-on hardware stays off: %s", error);
    } else {
        detail::s_active = detail::s_saved;
    }
}

// Result of each driver's init(), for the settings dialog. NOT_FINISHED until it ran.
struct Status {
    esp_err_t i2c1 = ESP_ERR_NOT_FINISHED;
    esp_err_t speaker = ESP_ERR_NOT_FINISHED;
    esp_err_t audio_chip = ESP_ERR_NOT_FINISHED;
    esp_err_t pdm_mic = ESP_ERR_NOT_FINISHED;
    esp_err_t uart_midi = ESP_ERR_NOT_FINISHED;
    // Parts of the board itself. None of them stops the start when it fails (app_startup.hpp); ESP_ERR_NOT_FOUND =
    // not connected, ESP_ERR_NOT_SUPPORTED = not in this firmware.
    esp_err_t i2c0 = ESP_ERR_NOT_FINISHED;
    esp_err_t display = ESP_ERR_NOT_SUPPORTED;
    esp_err_t touch = ESP_ERR_NOT_SUPPORTED;
    esp_err_t backlight = ESP_ERR_NOT_SUPPORTED;
    esp_err_t onboard_codec = ESP_ERR_NOT_SUPPORTED;
    esp_err_t usb_host = ESP_ERR_NOT_SUPPORTED;
    esp_err_t console = ESP_ERR_NOT_SUPPORTED;
};
inline Status &status() {
    static Status s;
    return s;
}

} // namespace Feature::Hardware
