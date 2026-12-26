#pragma once

#include "app_core.hpp"
#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "features/audio/codec_controls.hpp"
#include "features/audio/es8388_manager.hpp"
#include "features/audio/i2s_port.hpp"
#include "features/audio/wm8960_manager.hpp"
#include "features/io/hardware_settings.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include <atomic>
#include <cmath>

// The add-on audio chip: one DAC, amp or codec wired by the user and selected in the web UI
// (features/io/hardware_settings.hpp). Owns the I2S port, whichever chip it is; the chip drivers only
// touch registers. Played and recorded by the "External I2S-Out"/"External I2S-In" widgets.
//
// Settings of a chip with registers (input, gains, levels) belong to the device, not to a preset: they
// are changed live in the web UI ("Codec controls") and stored in NVS.
namespace Feature::Audio::ChipButton {

/** @brief Fired once per confirmed (debounced) button press. */
struct Event {};
using EventCallback = void (*)(const Event& event);

namespace {
inline EventCallback s_callback         = nullptr;
inline TaskHandle_t  s_debounce_task    = nullptr;
inline gpio_num_t    s_pin              = GPIO_NUM_NC;
constexpr uint32_t   DEBOUNCE_MS        = 50;

// esp_timer is not ISR-safe to call from a GPIO ISR, so debouncing is handed off to a
// small dedicated task via a (ISR-safe) task notification instead.
void IRAM_ATTR gpio_isr_handler(void* /*arg*/) {
    BaseType_t higher_priority_task_woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_debounce_task, &higher_priority_task_woken);
    portYIELD_FROM_ISR(higher_priority_task_woken);
}

void debounce_task(void* /*arg*/) {
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        if (gpio_get_level(s_pin) != 0) continue; // still active-low pressed?
        if (s_callback != nullptr) {
            const Event event{};
            s_callback(event);
        }
    }
}
} // namespace

/**
 * @brief Register a callback invoked once per debounced button press. Pass nullptr to
 *        unregister. Only one callback is stored at a time.
 */
inline void set_callback(EventCallback callback) {
    s_callback = callback;
}

/**
 * @brief Configure the audio board's button (GPIO input + ISR + debounce timer).
 *        Called from Feature::Audio::External::init(); safe to skip if the pin isn't configured.
 */
inline esp_err_t init_button() {
    constexpr const char* TAG = "FeatureAudioButton";
    const int button = Feature::Hardware::active().audio_chip.button;
    if (button < 0) return ESP_ERR_NOT_SUPPORTED;
    s_pin = static_cast<gpio_num_t>(button);

    // A GPIO debounce poll, not audio sample data, so this stays on the main core
    // (see app_core.hpp) rather than the audio core alongside the codec's I2S/I2C work.
    if (xTaskCreatePinnedToCore(debounce_task, "audio_btn", 2048, nullptr, 5, &s_debounce_task,
                                App::MAIN_CORE) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create button debounce task");
        return ESP_ERR_NO_MEM;
    }

    gpio_config_t io_conf = {};
    io_conf.intr_type    = GPIO_INTR_NEGEDGE;
    io_conf.mode          = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask  = (1ULL << s_pin);
    io_conf.pull_up_en    = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_conf);

    // First caller wins - nothing else in this codebase installs the shared ISR service yet.
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { // INVALID_STATE = already installed
        ESP_LOGE(TAG, "Failed to install GPIO ISR service: %s", esp_err_to_name(err));
        return err;
    }
    err = gpio_isr_handler_add(s_pin, gpio_isr_handler, nullptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add GPIO ISR handler: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Button initialized on GPIO%d", s_pin);
    return ESP_OK;
}

} // namespace Feature::Audio::ChipButton

namespace Feature::Audio::External {

using Feature::Hardware::AudioChip;

namespace detail {
constexpr const char *kTag = "FeatureAudioExternal";
constexpr const char *kNvsNamespace = "codec_ctrl";

inline I2sPort s_port;
inline bool s_running = false;
inline std::atomic<float> s_values[kMaxCodecControls]; // what the user wants
inline float s_written[kMaxCodecControls] = {};        // what the chip has, NAN = unknown
inline std::atomic<bool> s_write_failed{false};
inline std::atomic<bool> s_dirty{false}; // s_values differ from NVS
inline TaskHandle_t s_task = nullptr;
inline SemaphoreHandle_t s_store_lock = nullptr;

struct ControlTable {
    const CodecControl *controls = nullptr;
    int count = 0;
};
inline ControlTable table(AudioChip chip) {
    static_assert(WM8960::kControlCount <= kMaxCodecControls && ES8388::kControlCount <= kMaxCodecControls);
    switch (chip) {
        case AudioChip::Wm8960: return {WM8960::kControls, WM8960::kControlCount};
        case AudioChip::Es8388: return {ES8388::kControls, ES8388::kControlCount};
        default:                return {};
    }
}
inline ControlTable table() { return table(Feature::Hardware::active().audio_chip.type); }

inline bool valid(const CodecControl &c, double value) {
    if (c.kind == ControlKind::Choice) {
        for (int i = 0; i < c.choice_count; ++i) {
            if (value == static_cast<double>(c.choices[i])) return true;
        }
        return false;
    }
    if (c.kind == ControlKind::Switch) return value == 0.0 || value == 1.0;
    return value >= static_cast<double>(c.min) && value <= static_cast<double>(c.max);
}

inline void load_values() {
    const ControlTable t = table();
    for (int i = 0; i < t.count; ++i) {
        s_values[i] = t.controls[i].fallback;
        s_written[i] = NAN;
    }
    nvs_handle_t nvs = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &nvs) != ESP_OK) return;
    char json[384];
    size_t len = sizeof(json);
    const char *key = Feature::Hardware::audio_chip_name(Feature::Hardware::active().audio_chip.type);
    cJSON *root = nvs_get_str(nvs, key, json, &len) == ESP_OK ? cJSON_Parse(json) : nullptr;
    nvs_close(nvs);
    for (int i = 0; i < t.count; ++i) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, t.controls[i].key);
        if (cJSON_IsNumber(item) && valid(t.controls[i], item->valuedouble)) {
            s_values[i] = static_cast<float>(item->valuedouble);
        }
    }
    cJSON_Delete(root);
}

// Writes every control whose value differs from what the chip has.
inline void write_changes() {
    const ControlTable t = table();
    float values[kMaxCodecControls] = {};
    for (int i = 0; i < t.count; ++i) values[i] = s_values[i];
    bool failed = false;
    for (int i = 0; i < t.count; ++i) {
        if (values[i] == s_written[i]) continue; // never true for NAN
        esp_err_t err = ESP_FAIL;
        for (int attempt = 0; attempt < 3 && err != ESP_OK; ++attempt) {
            err = Feature::Hardware::active().audio_chip.type == AudioChip::Wm8960 ? WM8960::apply(i, values)
                                                                                 : ES8388::apply(i, values);
        }
        if (err == ESP_OK) {
            s_written[i] = values[i];
        } else {
            failed = true;
            ESP_LOGW(kTag, "%s: write failed", t.controls[i].label);
        }
    }
    s_write_failed = failed;
}

// The only writer after init(): I2C never blocks the web server or the engine.
inline void control_task(void *);
} // namespace detail

/** @brief Stores changed control values now instead of a second after the last change. */
inline void flush() {
    using namespace detail;
    if (s_store_lock == nullptr) return;
    xSemaphoreTake(s_store_lock, portMAX_DELAY);
    if (s_dirty.exchange(false)) {
        const ControlTable t = table();
        cJSON *root = cJSON_CreateObject();
        for (int i = 0; i < t.count; ++i) cJSON_AddNumberToObject(root, t.controls[i].key, s_values[i]);
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        nvs_handle_t nvs = 0;
        esp_err_t err = json != nullptr ? nvs_open(kNvsNamespace, NVS_READWRITE, &nvs) : ESP_ERR_NO_MEM;
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, Feature::Hardware::audio_chip_name(Feature::Hardware::active().audio_chip.type), json);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        cJSON_free(json);
        if (err != ESP_OK) ESP_LOGE(kTag, "Storing the codec controls failed: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(s_store_lock);
}

inline void detail::control_task(void *) {
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        do {
            write_changes();
        } while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) != 0); // a slider still moves
        flush();
    }
}

/** @brief True when the chip runs and has settings to change. */
inline bool controls_available() { return detail::s_running && detail::table().count > 0; }

/** @brief True when the chip runs and its DIN pin is wired. */
inline bool input_available() { return detail::s_running && detail::s_port.rx() != nullptr; }

/** @brief Raw I2S TX channel SynthEngine writes to; nullptr when no chip runs. */
inline i2s_chan_handle_t get_tx_handle() { return detail::s_running ? detail::s_port.tx() : nullptr; }
inline i2s_chan_handle_t get_rx_handle() { return detail::s_running ? detail::s_port.rx() : nullptr; }
/** @brief Input block for the engine, see I2sPort::read(). Render task only. */
inline void read_block_stereo(float *left, float *right, size_t frames) { detail::s_port.read(left, right, frames); }
inline uint32_t underrunCount() { return detail::s_port.underrunCount(); }
inline int64_t lastUnderrunUs() { return detail::s_port.lastUnderrunUs(); }
inline void resetUnderrunCount() { detail::s_port.resetUnderrunCount(); }

/** @brief Controls of the running chip with their values, as JSON object; the caller owns it. */
inline cJSON *controls_json() {
    using namespace detail;
    const auto &cfg = Feature::Hardware::active().audio_chip;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "chip", Feature::Hardware::audio_chip_name(cfg.type));
    cJSON_AddBoolToObject(root, "available", controls_available());
    cJSON_AddBoolToObject(root, "writeFailed", s_write_failed);
    cJSON *list = cJSON_AddArrayToObject(root, "controls");
    if (!controls_available()) return root;
    const ControlTable t = table();
    for (int i = 0; i < t.count; ++i) {
        const CodecControl &c = t.controls[i];
        if (c.capture && cfg.din < 0) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", c.key);
        cJSON_AddStringToObject(o, "label", c.label);
        cJSON_AddStringToObject(o, "group", c.capture ? "input" : "output");
        cJSON_AddStringToObject(o, "unit", c.unit);
        cJSON_AddNumberToObject(o, "value", s_values[i]);
        if (c.kind == ControlKind::Switch) {
            cJSON_AddStringToObject(o, "kind", "switch");
        } else if (c.kind == ControlKind::Choice) {
            cJSON_AddStringToObject(o, "kind", "choice");
            cJSON_AddItemToObject(o, "choices", cJSON_CreateFloatArray(c.choices, c.choice_count));
        } else {
            cJSON_AddStringToObject(o, "kind", "range");
            cJSON_AddNumberToObject(o, "min", c.min);
            cJSON_AddNumberToObject(o, "max", c.max);
            cJSON_AddNumberToObject(o, "step", c.step);
        }
        if (c.inputs != 0) {
            cJSON *inputs = cJSON_AddArrayToObject(o, "inputs");
            for (int n = 1; n < 8; ++n) {
                if (c.inputs & (1 << n)) cJSON_AddItemToArray(inputs, cJSON_CreateNumber(n));
            }
        }
        cJSON_AddItemToArray(list, o);
    }
    return root;
}

/**
 * @brief Sets controls from {"key": number, ...}. All or nothing; on failure `error` holds a message.
 *        The chip is written from a task of its own, this returns at once.
 */
inline bool set_controls(const cJSON *values, char *error, size_t error_size) {
    using namespace detail;
    if (!controls_available()) {
        snprintf(error, error_size, "No audio chip with settings is running");
        return false;
    }
    const ControlTable t = table();
    const auto find = [&t](const char *key) {
        for (int i = 0; i < t.count; ++i) {
            if (strcmp(t.controls[i].key, key) == 0) return i;
        }
        return -1;
    };
    // Keys come from the request: never repeat them in the message, it is sent as JSON.
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, values) {
        const int i = find(item->string);
        if (i < 0) {
            snprintf(error, error_size, "This chip has no such setting");
            return false;
        }
        if (!cJSON_IsNumber(item) || !valid(t.controls[i], item->valuedouble)) {
            snprintf(error, error_size, "%s: value out of range", t.controls[i].label);
            return false;
        }
    }
    cJSON_ArrayForEach(item, values) s_values[find(item->string)] = static_cast<float>(item->valuedouble);
    s_dirty = true;
    xTaskNotifyGive(s_task);
    return true;
}

/** @brief Starts the selected chip. ESP_ERR_NOT_SUPPORTED when none is selected. */
inline esp_err_t init() {
    using namespace detail;
    const auto &cfg = Feature::Hardware::active().audio_chip;
    if (cfg.type == AudioChip::None) return ESP_ERR_NOT_SUPPORTED;

    const int port = Feature::Hardware::i2s_ports().audio_chip;
    const I2sPinout pins = {cfg.bclk, cfg.lrck, cfg.dout, cfg.din, cfg.mclk};
    // The clock matters to a chip that derives its own from ours. Next to the onboard amp every chip must
    // use the same source: the engine writes to both, two sources would drift apart until one runs dry.
    const bool use_apll =
        Feature::Hardware::kBuiltInSpeaker || cfg.type != AudioChip::Wm8960 || cfg.mclk >= 0;

    esp_err_t err = ESP_OK;
    if (cfg.type == AudioChip::Wm8960) {
        err = WM8960::begin(cfg); // before the I2S clocks run
        if (err == ESP_OK) err = s_port.init(kTag, port, pins, use_apll);
    } else {
        err = s_port.init(kTag, port, pins, use_apll);
        if (err == ESP_OK && cfg.type == AudioChip::Es8388) err = ES8388::begin(cfg); // needs MCLK
    }
    if (err != ESP_OK) return err;

    if (table().count > 0) {
        load_values();
        write_changes();
        s_store_lock = xSemaphoreCreateMutex();
        if (s_store_lock == nullptr || xTaskCreatePinnedToCore(control_task, "codec_ctrl", 4096, nullptr, 3, &s_task,
                                                               App::MAIN_CORE) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (cfg.enable >= 0) { // last, once the clocks are set up: avoids the start-up pop
        gpio_config_t io = {};
        io.pin_bit_mask = 1ULL << cfg.enable;
        io.mode = GPIO_MODE_OUTPUT;
        err = gpio_config(&io);
        if (err == ESP_OK) err = gpio_set_level(static_cast<gpio_num_t>(cfg.enable), 1);
        if (err != ESP_OK) ESP_LOGW(kTag, "Failed to switch the enable pin: %s", esp_err_to_name(err));
    }
    const esp_err_t button_err = ChipButton::init_button();
    if (button_err != ESP_OK && button_err != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(kTag, "Button init failed: %s", esp_err_to_name(button_err));
    }
    s_running = true;
    ESP_LOGI(kTag, "%s on I2S%d (BCLK:%d LRCK:%d DOUT:%d DIN:%d MCLK:%d enable:%d)",
             Feature::Hardware::audio_chip_name(cfg.type), port, cfg.bclk, cfg.lrck, cfg.dout, cfg.din, cfg.mclk,
             cfg.enable);
    return ESP_OK;
}

} // namespace Feature::Audio::External
