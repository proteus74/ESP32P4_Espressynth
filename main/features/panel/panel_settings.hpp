#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "soc/adc_channel.h"
#include "soc/soc_caps.h"

#include "Panel.h"

// Rotary encoders, push buttons and pots wired by the user ("Panel 1".."Panel 16"): which pins, how they behave and
// which device-wide function they have. What they move in a patch is learned per control and stored in the preset
// (WidgetSlot::panel). In NVS like the add-on hardware, so that an update keeps the wiring. Changes take effect at once
// (panel_manager.hpp).
namespace Feature::Panel {

enum class Kind : uint8_t { None, Encoder, Button, Pot, Ads };
enum class Turn : uint8_t { Auto, None, Tempo, Volume, Preset, Page };
enum class Press : uint8_t { Auto, None, PrevPreset, NextPreset, PrevPage, NextPage, PlayStop, Panic };

constexpr const char *kKindNames[] = {"none", "encoder", "button", "pot", "ads"};
constexpr const char *kTurnNames[] = {"auto", "none", "tempo", "volume", "preset", "page"};
constexpr const char *kPressNames[] = {"auto", "none", "prevPreset", "nextPreset", "prevPage", "nextPage", "playStop", "panic"};

struct Element {
    Kind kind = Kind::None;
    char name[24] = {};
    int8_t a = -1, b = -1;    // Encoder; Pot: a
    int8_t button = -1;       // Button; Encoder: -1 = has none
    uint8_t pulses = 4;       // Encoder: state changes per detent
    bool invert = false;
    bool accelerate = true;   // Encoder
    uint8_t port = 0, address = 0x48, channel = 0; // Ads: I2C bus, module, input A0..A3
    float low = 0.0f, high = 1.0f; // pots: readings at the end stops
    Turn turn = Turn::Auto;
    Press press = Press::Auto;

    bool turns() const { return kind == Kind::Encoder || pot(); }
    bool pot() const { return kind == Kind::Pot || kind == Kind::Ads; }
    bool presses() const { return kind == Kind::Button || (kind == Kind::Encoder && button >= 0); }
};

struct Settings {
    bool automatic = true; // elements without an assignment move the controls of the open page
    Element elements[panel::kElements];
};

namespace detail {
constexpr const char *kTag = "Panel";
inline Settings s_settings;
inline std::atomic<bool> s_dirty{false};

template <typename Enum, size_t N>
Enum from_name(const cJSON *object, const char *key, const char *const (&names)[N]) {
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
    for (size_t i = 0; name != nullptr && i < N; ++i)
        if (strcmp(name, names[i]) == 0) return static_cast<Enum>(i);
    return static_cast<Enum>(0);
}
inline double number(const cJSON *object, const char *key, double fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}
inline int pin(const cJSON *object, const char *key) {
    const double value = number(object, key, -1);
    return value >= 0 && value < SOC_GPIO_PIN_COUNT ? static_cast<int>(value) : -1;
}
} // namespace detail

/** @brief The present setup. Changed by apply_settings() (panel_manager.hpp) only. */
inline Settings &settings() { return detail::s_settings; }

inline bool any() {
    for (const Element &e : settings().elements)
        if (e.kind != Kind::None) return true;
    return false;
}

/** @brief ADC unit (0 or 1) and channel behind a pin; false for the pins without one. */
inline bool analog_pin(int pin, int &unit, int &channel) {
    constexpr int kPins[2][8] = {{ADC1_CHANNEL_0_GPIO_NUM, ADC1_CHANNEL_1_GPIO_NUM, ADC1_CHANNEL_2_GPIO_NUM, ADC1_CHANNEL_3_GPIO_NUM,
                                  ADC1_CHANNEL_4_GPIO_NUM, ADC1_CHANNEL_5_GPIO_NUM, ADC1_CHANNEL_6_GPIO_NUM, ADC1_CHANNEL_7_GPIO_NUM},
                                 {ADC2_CHANNEL_0_GPIO_NUM, ADC2_CHANNEL_1_GPIO_NUM, ADC2_CHANNEL_2_GPIO_NUM, ADC2_CHANNEL_3_GPIO_NUM,
                                  ADC2_CHANNEL_4_GPIO_NUM, ADC2_CHANNEL_5_GPIO_NUM, -1, -1}};
    for (unit = 0; unit < 2; ++unit)
        for (channel = 0; channel < 8; ++channel)
            if (kPins[unit][channel] == pin && pin >= 0) return true;
    return false;
}

/** @brief True when an element is wired to this pin. */
inline bool uses_pin(int pin) {
    if (pin < 0) return false;
    for (const Element &e : settings().elements)
        if (e.a == pin || e.b == pin || e.button == pin) return true;
    return false;
}

inline cJSON *to_json(const Settings &s) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "auto", s.automatic);
    cJSON *list = cJSON_AddArrayToObject(root, "elements");
    for (int i = 0; i < panel::kElements; ++i) {
        const Element &e = s.elements[i];
        if (e.kind == Kind::None) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToArray(list, o);
        cJSON_AddNumberToObject(o, "n", i + 1);
        cJSON_AddStringToObject(o, "type", kKindNames[static_cast<int>(e.kind)]);
        cJSON_AddStringToObject(o, "name", e.name);
        if (e.kind == Kind::Encoder) {
            cJSON_AddNumberToObject(o, "a", e.a);
            cJSON_AddNumberToObject(o, "b", e.b);
            cJSON_AddNumberToObject(o, "pulses", e.pulses);
            cJSON_AddBoolToObject(o, "accelerate", e.accelerate);
        }
        if (e.kind == Kind::Pot) cJSON_AddNumberToObject(o, "a", e.a);
        if (e.kind == Kind::Encoder || e.kind == Kind::Button) cJSON_AddNumberToObject(o, "button", e.button);
        if (e.kind == Kind::Ads) {
            cJSON_AddNumberToObject(o, "port", e.port);
            cJSON_AddNumberToObject(o, "address", e.address);
            cJSON_AddNumberToObject(o, "channel", e.channel);
        }
        if (e.pot()) {
            cJSON_AddNumberToObject(o, "low", static_cast<double>(e.low));
            cJSON_AddNumberToObject(o, "high", static_cast<double>(e.high));
        }
        if (e.turns()) {
            cJSON_AddBoolToObject(o, "invert", e.invert);
            cJSON_AddStringToObject(o, "turn", kTurnNames[static_cast<int>(e.turn)]);
        }
        if (e.presses()) cJSON_AddStringToObject(o, "press", kPressNames[static_cast<int>(e.press)]);
    }
    return root;
}

/** @brief Reads a setup; fields an element does not have are dropped. */
inline void from_json(const cJSON *root, Settings &out) {
    out = Settings();
    out.automatic = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "auto"));
    const cJSON *o = nullptr;
    cJSON_ArrayForEach(o, cJSON_GetObjectItemCaseSensitive(root, "elements")) {
        const double n = detail::number(o, "n", 0);
        if (!(n >= 1 && n <= panel::kElements)) continue;
        Element e;
        e.kind = detail::from_name<Kind>(o, "type", kKindNames);
        if (e.kind == Kind::None) continue;
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "name"));
        if (name != nullptr) {
            size_t length = strlen(name);
            if (length >= sizeof(e.name)) {
                length = sizeof(e.name) - 1;
                while (length > 0 && (static_cast<uint8_t>(name[length]) & 0xC0) == 0x80) --length; // whole characters
            }
            memcpy(e.name, name, length);
        }
        if (e.kind == Kind::Encoder || e.kind == Kind::Pot) e.a = static_cast<int8_t>(detail::pin(o, "a"));
        if (e.kind == Kind::Encoder) {
            e.b = static_cast<int8_t>(detail::pin(o, "b"));
            const int pulses = static_cast<int>(detail::number(o, "pulses", 4));
            e.pulses = static_cast<uint8_t>(pulses == 1 || pulses == 2 ? pulses : 4);
            e.accelerate = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(o, "accelerate"));
        }
        if (e.kind == Kind::Encoder || e.kind == Kind::Button) e.button = static_cast<int8_t>(detail::pin(o, "button"));
        if (e.kind == Kind::Ads) {
            e.port = detail::number(o, "port", 0) == 1 ? 1 : 0;
            const int address = static_cast<int>(detail::number(o, "address", 0x48));
            e.address = static_cast<uint8_t>(address >= 0x48 && address <= 0x4B ? address : 0x48);
            const int channel = static_cast<int>(detail::number(o, "channel", 0));
            e.channel = static_cast<uint8_t>(channel >= 0 && channel <= 3 ? channel : 0);
        }
        if (e.pot()) {
            const double low = detail::number(o, "low", 0), high = detail::number(o, "high", 1);
            if (low >= 0 && high <= 1 && high - low > 0.05) {
                e.low = static_cast<float>(low);
                e.high = static_cast<float>(high);
            }
        }
        if (e.turns()) {
            e.invert = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "invert"));
            e.turn = detail::from_name<Turn>(o, "turn", kTurnNames);
            if (e.pot() && (e.turn == Turn::Preset || e.turn == Turn::Page)) e.turn = Turn::Auto;
        }
        if (e.presses()) e.press = detail::from_name<Press>(o, "press", kPressNames);
        out.elements[static_cast<int>(n) - 1] = e;
    }
}

/** @brief Loads the stored setup. Once at boot, after NVS. */
inline void load() {
    nvs_handle_t nvs = 0;
    if (nvs_open("panel", NVS_READONLY, &nvs) != ESP_OK) return; // never saved
    size_t length = 0;
    char *json = nullptr;
    if (nvs_get_blob(nvs, "json", nullptr, &length) == ESP_OK && length > 0 && length < 8192)
        json = static_cast<char *>(cJSON_malloc(length));
    const bool ok = json != nullptr && nvs_get_blob(nvs, "json", json, &length) == ESP_OK;
    nvs_close(nvs);
    if (ok) {
        cJSON *root = cJSON_ParseWithLength(json, length);
        if (root != nullptr) from_json(root, settings());
        cJSON_Delete(root);
    }
    cJSON_free(json);
}

inline void request_save() { detail::s_dirty.store(true); }

/** @brief Writes a changed setup. In an output pause: flash writes stall the audio. */
inline void save_if_changed() {
    if (!detail::s_dirty.exchange(false)) return;
    cJSON *root = to_json(settings());
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    nvs_handle_t nvs = 0;
    esp_err_t err = json != nullptr ? nvs_open("panel", NVS_READWRITE, &nvs) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, "json", json, strlen(json));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    cJSON_free(json);
    if (err != ESP_OK) ESP_LOGE(detail::kTag, "saving failed: %s", esp_err_to_name(err));
}

} // namespace Feature::Panel
