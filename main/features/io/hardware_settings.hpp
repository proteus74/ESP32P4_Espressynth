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
#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

// Add-on hardware (I2C1, WM8960, I2S DAC/amp, PDM microphone, I2C CV modules), wired by the user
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
struct Wm8960Settings {
    bool enabled = false;
    int i2c_port = 0;
    int bclk = -1;
    int lrck = -1;
    int dout = -1;
    int din = -1;    // -1 = playback only
    int button = -1; // -1 = no button
};
// Any I2S output without registers: NS4168, MAX98357A, PCM5102, ...
struct I2sOutSettings {
    bool enabled = false;
    int bclk = -1;
    int lrck = -1;
    int dout = -1;
    int enable = -1; // active high: NS4168 CTRL, MAX98357A SD, PCM5102 XSMT. -1 = not wired
};
struct PdmMicSettings {
    bool enabled = false;
    int clk = -1;
    int din = -1;
    int gain = 8; // digital, 1-64: a bare MEMS mic is quiet
};
struct Settings {
    I2c1Settings i2c1;
    Wm8960Settings wm8960;
    I2sOutSettings i2s_out;
    PdmMicSettings pdm_mic;
    bool ads1115 = false;
    bool gp8413 = false;
};

#if defined(CONFIG_BOARD_CROWPANEL_5INCH)
constexpr bool kI2sOutFixed = true;
constexpr bool kPdmMicFixed = true;
#else
constexpr bool kI2sOutFixed = false;
constexpr bool kPdmMicFixed = false;
#endif

namespace detail {
constexpr const char *kTag = "HardwareSettings";
constexpr const char *kNvsNamespace = "addon_hw";
constexpr const char *kNvsKey = "json";
constexpr int kI2sPorts = 3;

inline Settings with_fixed_hardware(Settings s) {
#if defined(CONFIG_BOARD_CROWPANEL_5INCH)
    // The amp is switched by the STC8 co-MCU, not by a GPIO (ns4168_manager.hpp).
    s.i2s_out = {true, CurrentBoard::PIN_I2S_BCLK, CurrentBoard::PIN_I2S_LRCK, CurrentBoard::PIN_I2S_DOUT, -1};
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
constexpr int kMaxClaims = 13;

// Every pin the enabled devices of `s` use, unset optional ones included.
inline int claims(const Settings &s, Claim (&out)[kMaxClaims]) {
    int n = 0;
    if (s.i2c1.enabled) {
        out[n++] = {s.i2c1.sda, "I2C1", "SDA", true, true, false};
        out[n++] = {s.i2c1.scl, "I2C1", "SCL", true, true, false};
    }
    if (s.wm8960.enabled) {
        out[n++] = {s.wm8960.bclk, "WM8960", "BCLK", true, true, false};
        out[n++] = {s.wm8960.lrck, "WM8960", "LRCLK", true, true, false};
        out[n++] = {s.wm8960.dout, "WM8960", "DOUT", true, true, false};
        out[n++] = {s.wm8960.din, "WM8960", "DIN", false, false, false};
        out[n++] = {s.wm8960.button, "WM8960", "button", false, false, false};
    }
    if (s.i2s_out.enabled) {
        out[n++] = {s.i2s_out.bclk, "I2S DAC", "BCLK", true, true, kI2sOutFixed};
        out[n++] = {s.i2s_out.lrck, "I2S DAC", "LRCLK", true, true, kI2sOutFixed};
        out[n++] = {s.i2s_out.dout, "I2S DAC", "DOUT", true, true, kI2sOutFixed};
        out[n++] = {s.i2s_out.enable, "I2S DAC", "enable", true, false, kI2sOutFixed};
    }
    if (s.pdm_mic.enabled) {
        out[n++] = {s.pdm_mic.clk, "PDM microphone", "CLK", true, true, kPdmMicFixed};
        out[n++] = {s.pdm_mic.din, "PDM microphone", "DATA", false, true, kPdmMicFixed};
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
 */
inline const char *other_pin_owner(int pin, int led_pin) {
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
    if (s.wm8960.enabled) {
        if (s.wm8960.i2c_port == 1 && !s.i2c1.enabled) {
            snprintf(error, error_size, "WM8960 is set to I2C1, but I2C1 is off");
            return false;
        }
#if !defined(CONFIG_APP_ENABLE_I2C0)
        if (s.wm8960.i2c_port == 0) {
            snprintf(error, error_size, "WM8960 is set to I2C0, but this firmware has no I2C0");
            return false;
        }
#endif
    }
    int i2s_devices = (s.wm8960.enabled ? 1 : 0) + (s.i2s_out.enabled ? 1 : 0) + (s.pdm_mic.enabled ? 1 : 0);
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
    int wm8960 = -1;
    int i2s_out = -1;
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
    if (s.i2s_out.enabled) ports.i2s_out = take(1);
    if (s.wm8960.enabled) ports.wm8960 = take(1);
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
    o = cJSON_AddObjectToObject(root, "wm8960");
    cJSON_AddBoolToObject(o, "enabled", s.wm8960.enabled);
    cJSON_AddNumberToObject(o, "i2cPort", s.wm8960.i2c_port);
    cJSON_AddNumberToObject(o, "bclk", s.wm8960.bclk);
    cJSON_AddNumberToObject(o, "lrck", s.wm8960.lrck);
    cJSON_AddNumberToObject(o, "dout", s.wm8960.dout);
    cJSON_AddNumberToObject(o, "din", s.wm8960.din);
    cJSON_AddNumberToObject(o, "button", s.wm8960.button);
    o = cJSON_AddObjectToObject(root, "i2sOut");
    cJSON_AddBoolToObject(o, "enabled", s.i2s_out.enabled);
    cJSON_AddNumberToObject(o, "bclk", s.i2s_out.bclk);
    cJSON_AddNumberToObject(o, "lrck", s.i2s_out.lrck);
    cJSON_AddNumberToObject(o, "dout", s.i2s_out.dout);
    cJSON_AddNumberToObject(o, "enable", s.i2s_out.enable);
    o = cJSON_AddObjectToObject(root, "pdmMic");
    cJSON_AddBoolToObject(o, "enabled", s.pdm_mic.enabled);
    cJSON_AddNumberToObject(o, "clk", s.pdm_mic.clk);
    cJSON_AddNumberToObject(o, "din", s.pdm_mic.din);
    cJSON_AddNumberToObject(o, "gain", s.pdm_mic.gain);
    cJSON_AddBoolToObject(root, "ads1115", s.ads1115);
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
    o = cJSON_GetObjectItemCaseSensitive(root, "wm8960");
    s.wm8960 = {json_bool(o, "enabled"), json_int(o, "i2cPort", 0) == 1 ? 1 : 0, json_int(o, "bclk", -1),
                json_int(o, "lrck", -1), json_int(o, "dout", -1), json_int(o, "din", -1), json_int(o, "button", -1)};
    o = cJSON_GetObjectItemCaseSensitive(root, "i2sOut");
    s.i2s_out = {json_bool(o, "enabled"), json_int(o, "bclk", -1), json_int(o, "lrck", -1),
                 json_int(o, "dout", -1), json_int(o, "enable", -1)};
    o = cJSON_GetObjectItemCaseSensitive(root, "pdmMic");
    const int gain = json_int(o, "gain", 8);
    s.pdm_mic = {json_bool(o, "enabled"), json_int(o, "clk", -1), json_int(o, "din", -1),
                 gain < 1 ? 1 : gain > 64 ? 64 : gain};
    s.ads1115 = json_bool(root, "ads1115");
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
    esp_err_t wm8960 = ESP_ERR_NOT_FINISHED;
    esp_err_t i2s_out = ESP_ERR_NOT_FINISHED;
    esp_err_t pdm_mic = ESP_ERR_NOT_FINISHED;
};
inline Status &status() {
    static Status s;
    return s;
}

} // namespace Feature::Hardware
