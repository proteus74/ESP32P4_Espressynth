#pragma once

#include <atomic>
#include <cmath>
#include <iterator>

#include "esp_attr.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "driver/i2c_master.h"
#include "esp_adc/adc_continuous.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/gpio_reg.h"

#include "boards/board_init.hpp"
#include "features/io/hardware_settings.hpp"
#include "features/panel/panel_settings.hpp"
#include "features/synth/synth_manager.hpp"

#if defined(CONFIG_APP_ENABLE_LVGL)
#include "features/display/touch_ui.hpp"
#endif

// Reads the panel elements (panel_settings.hpp) and turns them into events for the engine (SynthEngine::postPanelEvent)
// or into device-wide functions. A timer interrupt samples encoders and buttons 2000 times a second, one task on
// core 0 does the rest every 10 ms. An ADS1115 is read by a task of its own, because the bus is slow. Nothing of it runs
// without elements.
namespace Feature::Panel {
namespace detail {

constexpr uint32_t kSampleHz = 2000;
constexpr uint32_t kTickMs = 10;
constexpr uint32_t kPulseMs = 50;      // how long a push on an encoder holds a Button of the patch
constexpr uint32_t kBrowserMs = 50;    // between two messages to the browsers

// Written by the interrupt (raw contacts); the setup only while the timer stands still.
struct Contacts {
    int8_t a = -1, b = -1, button = -1;
    uint8_t pulses = 4;
    panel::Quadrature quadrature;
    panel::Debounce debounce;
    int16_t turned = 0, turned_pressed = 0; // detents since the task looked, without and with the button held
    uint8_t edges = 0;                      // the same for the button
};
inline Contacts s_contacts[panel::kElements];
inline portMUX_TYPE s_contacts_lock = portMUX_INITIALIZER_UNLOCKED;
inline gptimer_handle_t s_timer = nullptr;
inline bool s_timer_running = false;

// What the task knows about an element.
struct Runtime {
    panel::Accelerator accelerator;
    panel::PotFilter filter;
    bool pressed = false, turned_while_pressed = false;
    uint32_t release_ms = 0; // a push on an encoder ends then, 0 = none
    float sent = -1.0f;      // pot: the last position handed on
    // for the browsers
    bool changed = false;
    int turned = 0;
    uint32_t message_ms = 0;
};
inline Runtime s_runtime[panel::kElements];
inline std::atomic<float> s_reading[panel::kElements]; // pots: 0..1 of the supply, -1 = not found
inline adc_continuous_handle_t s_adc = nullptr; // measures all pots by DMA; single reads would wait 145 us each
inline SemaphoreHandle_t s_lock = nullptr; // the setup; taken by the tasks while they use it
inline std::atomic<bool> s_configure{false};
inline TaskHandle_t s_task = nullptr;
inline TaskHandle_t s_ads_task = nullptr;
inline void (*s_broadcast)(const char *json) = nullptr;
inline void (*s_settings_changed)() = nullptr;
#if !defined(CONFIG_APP_ENABLE_LVGL)
// Without a touch display, elements that were not learned move the first page of the preset.
inline void (*s_read_first_page)(panel::Page &page) = nullptr;
constexpr uint32_t kTaskStack = 6144;

inline void follow_preset() {
    static uint32_t sequence = UINT32_MAX;
    static auto *page = static_cast<panel::Page *>(heap_caps_malloc(sizeof(panel::Page), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const uint32_t now = Synth::engine().presetChangeSequence();
    if (now == sequence || page == nullptr || s_read_first_page == nullptr) return;
    sequence = now;
    *page = panel::Page();
    s_read_first_page(*page);
    Synth::engine().setPanelPage(*page);
}
#else
constexpr uint32_t kTaskStack = 4096;
#endif

inline bool IRAM_ATTR on_sample(gptimer_handle_t, const gptimer_alarm_event_data_t *, void *) {
    const uint64_t levels = REG_READ(GPIO_IN_REG) | static_cast<uint64_t>(REG_READ(GPIO_IN1_REG)) << 32;
    portENTER_CRITICAL_ISR(&s_contacts_lock);
    for (Contacts &c : s_contacts) {
        if (c.button >= 0) {
            const bool before = c.debounce.pressed();
            c.debounce.sample(!(levels >> c.button & 1));
            if (c.debounce.pressed() != before && c.edges < 200) ++c.edges;
        }
        if (c.a >= 0) {
            const int detents = c.quadrature.sample(levels >> c.a & 1, levels >> c.b & 1, c.pulses);
            if (detents != 0) (c.debounce.pressed() ? c.turned_pressed : c.turned) += static_cast<int16_t>(detents);
        }
    }
    portEXIT_CRITICAL_ISR(&s_contacts_lock);
    return false;
}

inline void input_pin(int pin) {
    if (pin < 0) return;
    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << pin;
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE; // the contacts close to GND
    gpio_config(&config);
}

inline void start_adc(adc_digi_pattern_config_t *pattern, int count, const bool (&units)[2]) {
    if (s_adc != nullptr) {
        adc_continuous_stop(s_adc);
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
    }
    if (count == 0) return;
    adc_continuous_handle_cfg_t memory = {};
    memory.max_store_buf_size = 2048;
    memory.conv_frame_size = 256;
    memory.flags.flush_pool = 1; // the newest ones count
    adc_continuous_config_t config = {};
    config.pattern_num = static_cast<uint32_t>(count);
    config.adc_pattern = pattern;
    config.sample_freq_hz = 16000; // all pots together: 160 in a tick of the task
    config.conv_mode = units[0] && units[1] ? ADC_CONV_BOTH_UNIT : units[0] ? ADC_CONV_SINGLE_UNIT_1 : ADC_CONV_SINGLE_UNIT_2;
    esp_err_t err = adc_continuous_new_handle(&memory, &s_adc);
    if (err == ESP_OK) err = adc_continuous_config(s_adc, &config);
    if (err == ESP_OK) err = adc_continuous_start(s_adc);
    if (err == ESP_OK) return;
    ESP_LOGE(kTag, "ADC: %s", esp_err_to_name(err));
    if (s_adc != nullptr) adc_continuous_deinit(s_adc);
    s_adc = nullptr;
}

// Averages what the ADC measured since the last call.
inline void read_adc() {
    if (s_adc == nullptr) return;
    alignas(4) static uint8_t raw[512];
    EXT_RAM_BSS_ATTR static adc_continuous_data_t values[sizeof(raw) / SOC_ADC_DIGI_RESULT_BYTES];
    uint32_t sum[2][8] = {}, count[2][8] = {};
    for (int block = 0; block < 4; ++block) { // the driver holds no more than that
        uint32_t bytes = 0, parsed = 0;
        if (adc_continuous_read(s_adc, raw, sizeof(raw), &bytes, 0) != ESP_OK ||
            adc_continuous_parse_data(s_adc, raw, bytes, values, &parsed) != ESP_OK) break;
        for (uint32_t i = 0; i < parsed; ++i) {
            const auto &v = values[i];
            if (!v.valid || v.unit > ADC_UNIT_2 || v.channel >= 8) continue;
            sum[v.unit][v.channel] += v.raw_data;
            ++count[v.unit][v.channel];
        }
    }
    for (int i = 0; i < panel::kElements; ++i) {
        const Element &e = settings().elements[i];
        int unit, channel;
        if (e.kind != Kind::Pot || !analog_pin(e.a, unit, channel) || count[unit][channel] == 0) continue;
        s_reading[i].store(static_cast<float>(sum[unit][channel]) / (static_cast<float>(count[unit][channel]) * 4095.0f));
    }
}

// Panel task, which also owns the timer interrupt: it runs on this core.
inline void configure() {
    if (s_timer_running) gptimer_stop(s_timer);
    s_timer_running = false;
    adc_digi_pattern_config_t adc_pattern[SOC_ADC_PATT_LEN_MAX] = {};
    int adc_channels = 0;
    bool adc_units[2] = {};
    bool sampled = false;
    uint16_t turn_free = 0, press_free = 0, resets = 0;
    const Settings &s = settings();
    for (int i = 0; i < panel::kElements; ++i) {
        const Element &e = s.elements[i];
        s_contacts[i] = Contacts();
        s_runtime[i] = Runtime();
        s_reading[i].store(-1.0f);
        const auto bit = static_cast<uint16_t>(1u << i);
        if (s.automatic && e.turns() && e.turn == Turn::Auto) turn_free |= bit;
        if (s.automatic && e.kind == Kind::Button && e.press == Press::Auto) press_free |= bit;
        if (e.kind == Kind::Encoder && e.press == Press::Auto) resets |= bit;
        if (e.kind == Kind::Encoder || e.kind == Kind::Button) {
            Contacts &c = s_contacts[i];
            c.a = e.b >= 0 ? e.a : -1;
            c.b = e.b;
            c.button = e.button;
            c.pulses = e.pulses;
            for (const int pin : {c.a, c.b, c.button}) input_pin(pin);
            sampled = true;
        } else if (e.kind == Kind::Pot) {
            int unit, channel;
            if (!analog_pin(e.a, unit, channel)) continue;
            adc_digi_pattern_config_t &pattern = adc_pattern[adc_channels++]; // validate(): each pin once
            pattern.unit = unit;
            pattern.channel = channel;
            pattern.atten = ADC_ATTEN_DB_12; // up to the 3.3 V supply
            pattern.bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;
            adc_units[unit] = true;
        }
    }
    start_adc(adc_pattern, adc_channels, adc_units);
    Synth::engine().setPanelElements(turn_free, press_free, resets);
    if (!sampled) return;
    if (s_timer == nullptr) {
        gptimer_config_t config = {};
        config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
        config.direction = GPTIMER_COUNT_UP;
        config.resolution_hz = 1000000;
        gptimer_event_callbacks_t callbacks = {};
        callbacks.on_alarm = on_sample;
        gptimer_alarm_config_t alarm = {};
        alarm.alarm_count = 1000000 / kSampleHz;
        alarm.flags.auto_reload_on_alarm = true;
        if (gptimer_new_timer(&config, &s_timer) != ESP_OK ||
            gptimer_register_event_callbacks(s_timer, &callbacks, nullptr) != ESP_OK ||
            gptimer_set_alarm_action(s_timer, &alarm) != ESP_OK || gptimer_enable(s_timer) != ESP_OK) {
            ESP_LOGE(kTag, "no timer for the encoders and buttons");
            return;
        }
    }
    s_timer_running = gptimer_start(s_timer) == ESP_OK;
}

inline bool post(int element, panel::Event::Type type, int detents = 0, float value = 0.0f, float before = 0.0f) {
    const panel::Event event = {type, static_cast<uint8_t>(element), static_cast<int8_t>(std::clamp(detents, -127, 127)), value, before};
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (Synth::engine().postPanelEvent(event)) return true;
        vTaskDelay(pdMS_TO_TICKS(5)); // the engine takes them once per audio block
    }
    return false;
}

inline uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

inline void step_page(int direction) {
#if defined(CONFIG_APP_ENABLE_LVGL)
    ui_step_page(direction);
#else
    (void)direction;
#endif
}

inline void step_preset(int direction) {
    if (Synth::s_presetNavQueue != nullptr) xQueueOverwrite(Synth::s_presetNavQueue, &direction);
}

// Gives the function to this element alone. target: Synth::GlobalMidiTarget; element -1 = nobody.
inline void bind_global(int target, int element) {
    for (int i = 0; i < panel::kElements; ++i) {
        Element &e = settings().elements[i];
        const auto turn = target == Synth::kMidiTempo ? Turn::Tempo : target == Synth::kMidiVolume ? Turn::Volume : Turn::None;
        const auto press = target == Synth::kMidiPrevPreset   ? Press::PrevPreset
                           : target == Synth::kMidiNextPreset ? Press::NextPreset
                                                              : Press::None;
        if (turn != Turn::None && e.turns()) {
            if (i == element) e.turn = turn;
            else if (e.turn == turn) e.turn = Turn::Auto;
        }
        if (press != Press::None && e.presses()) {
            if (i == element) e.press = press;
            else if (e.press == press) e.press = Press::Auto;
        }
    }
    request_save();
    s_configure.store(true);
}

// "Learn" in the Global MIDI Controls on the display waits for a movement: is this it?
inline bool learned(int element, bool press) {
    int target = Synth::s_globalMidiLearn.load();
    if (target < 0 || press != (target == Synth::kMidiPrevPreset || target == Synth::kMidiNextPreset)) return false;
    if (!Synth::s_globalMidiLearn.compare_exchange_strong(target, -1)) return false;
    bind_global(target, element);
    if (s_settings_changed != nullptr) s_settings_changed();
    return true;
}

inline float round_to(float value, float step) { return roundf(value / step) * step; }

// Tempo or volume: `value` is a movement in steps, or the position of a pot that stood at `before`.
inline void set_global(int element, Turn target, bool pot, float value, float before) {
    auto &mc = synth::masterClock();
    auto &ds = synth::deviceSettings();
    const bool tempo = target == Turn::Tempo;
    if (tempo && (synth::transport().external() || !(mc.maxBpm > 0.0f))) return;
    const float scale = tempo ? mc.maxBpm / panel::kMax : 1.0f / panel::kMax;
    const float present = (tempo ? mc.bpm : ds.volume) / scale;
    auto &takeover = tempo ? mc.takeover : ds.volumeTakeover;
    const int controller = 0x10000 + element; // no MIDI controller has this number
    if (pot && panel::pickup(before, value, present) != 0) {
        // Only for the arrow and the message to the browsers.
        takeover.reset();
        takeover.feed(controller, static_cast<int>(value + 0.5f), static_cast<int>(present + 0.5f), now_ms());
        return;
    }
    if (tempo) {
        const float bpm = pot ? round_to(value * scale, 0.1f) : round_to(mc.bpm + value, 0.1f); // one detent = 1 BPM
        mc.bpm = std::clamp(bpm, 1.0f, mc.maxBpm);
    } else {
        ds.volume = synth::clampDeviceVolume(pot ? value * scale : ds.volume + value * scale);
        Synth::s_masterVolumeDirtyUs.store(esp_timer_get_time());
    }
    const int position = static_cast<int>(lroundf((tempo ? mc.bpm : ds.volume) / scale));
    takeover.reset();
    takeover.feed(controller, position, position, now_ms());
}

inline void turn(int i, int detents, float value) {
    Runtime &r = s_runtime[i];
    r.turned += detents;
    r.changed = true;
    if (learned(i, false)) return;
    const Turn target = settings().elements[i].turn;
    const bool bound = Synth::engine().panelTurnBound() >> i & 1;
    if (bound || target == Turn::Auto) post(i, panel::Event::Turn, detents, value);
    else if (target == Turn::Tempo || target == Turn::Volume) set_global(i, target, false, value, 0.0f);
    else if (target == Turn::Preset) step_preset(detents > 0 ? 1 : -1);
    else if (target == Turn::Page) step_page(detents > 0 ? 1 : -1);
}

inline void press(int i, bool down) {
    s_runtime[i].changed = true;
    if (down && learned(i, true)) return;
    const Press target = settings().elements[i].press;
    const bool bound = Synth::engine().panelPressBound() >> i & 1;
    if (bound || target == Press::Auto) {
        post(i, down ? panel::Event::Press : panel::Event::Release);
        return;
    }
    if (!down) return;
    switch (target) {
        case Press::PrevPreset: step_preset(-1); break;
        case Press::NextPreset: step_preset(1); break;
        case Press::PrevPage: step_page(-1); break;
        case Press::NextPage: step_page(1); break;
        case Press::PlayStop: synth::transport().requestRun(!synth::transport().running()); break;
        case Press::Panic: Synth::engine().requestPanic(); break;
        case Press::Auto:
        case Press::None: break;
    }
}

inline void poll_contacts(int i, const Element &e, uint32_t now) {
    Contacts &c = s_contacts[i];
    Runtime &r = s_runtime[i];
    portENTER_CRITICAL(&s_contacts_lock);
    int turned = c.turned, turned_pressed = c.turned_pressed;
    const uint8_t edges = c.edges;
    const bool pressed = c.debounce.pressed();
    c.turned = c.turned_pressed = 0;
    c.edges = 0;
    portEXIT_CRITICAL(&s_contacts_lock);
    if (e.invert) {
        turned = -turned;
        turned_pressed = -turned_pressed;
    }

    if (turned != 0) turn(i, turned, static_cast<float>(turned) * (e.accelerate ? r.accelerator.factor(turned, now) : 1.0f));
    if (turned_pressed != 0) {
        r.turned_while_pressed = true;
        turn(i, turned_pressed, static_cast<float>(turned_pressed) * 0.1f);
    }

    // More than one edge: a very short push, or two.
    for (int edge = std::min<int>(edges, 4); edge > 0; --edge) {
        r.pressed = edge & 1 ? pressed : !pressed;
        if (e.kind == Kind::Button) press(i, r.pressed);
        else if (r.pressed) r.turned_while_pressed = turned_pressed != 0;
        else if (!r.turned_while_pressed) { // the push of an encoder counts when it ends, unless it was for turning
            if (r.release_ms != 0) press(i, false);
            press(i, true);
            r.release_ms = (now + kPulseMs) | 1;
        }
        r.changed = true;
    }
    if (r.release_ms != 0 && static_cast<int32_t>(now - r.release_ms) >= 0) {
        r.release_ms = 0;
        press(i, false);
    }
}

inline void poll_pot(int i, const Element &e, uint32_t now) {
    Runtime &r = s_runtime[i];
    const float reading = s_reading[i].load();
    if (reading < 0.0f) {
        r.filter.reset(); // an ADS1115 that comes back must not make the value jump
        return;
    }
    const bool moved = r.filter.feed(panel::potPosition(reading, e.low, e.high, e.invert), now);
    const float position = r.filter.position();
    if (r.sent < 0.0f || !moved) {
        if (r.sent < 0.0f) r.sent = position;
        return;
    }
    r.changed = true;
    const float before = r.sent;
    if (learned(i, false)) {
        r.sent = position;
        return;
    }
    const bool bound = Synth::engine().panelTurnBound() >> i & 1;
    if (bound || e.turn == Turn::Auto) {
        if (!post(i, panel::Event::Position, 0, position, before)) return; // the next movement starts from `before` again
    } else if (e.turn == Turn::Tempo || e.turn == Turn::Volume) set_global(i, e.turn, true, position, before);
    r.sent = position;
}

// Live view and "Learn" in the browser.
inline void report(int i, const Element &e, uint32_t now) {
    Runtime &r = s_runtime[i];
    if (!r.changed || now - r.message_ms < kBrowserMs || s_broadcast == nullptr) return;
    char json[128];
    snprintf(json, sizeof(json), "{\"type\":\"panel\",\"n\":%d,\"turned\":%d,\"pressed\":%s,\"position\":%.1f}", i + 1,
             e.kind == Kind::Encoder ? r.turned : 0, r.pressed ? "true" : "false",
             e.pot() && r.sent >= 0.0f ? static_cast<double>(r.sent) : -1.0);
    s_broadcast(json);
    r.changed = false;
    r.turned = 0;
    r.message_ms = now;
}

// Tells the browsers what the panel moved in the patch: the newest value of each control, as a touch on the display does.
inline void report_changes(uint32_t now) {
    using Change = SynthEngine::PanelChange;
    EXT_RAM_BSS_ATTR static Change changes[panel::kElements * 2];
    static size_t count = 0;
    static uint32_t sent_ms = 0;
    const auto flush = [&] {
        for (size_t i = 0; i < count; ++i) {
            const Change &c = changes[i];
            char params[80];
            if (c.type == NodeType::Knob)
                snprintf(params, sizeof(params), "\"knobIndex\":%u,\"raw\":%g", c.index + 1u, static_cast<double>(c.a));
            else if (c.type == NodeType::Button)
                snprintf(params, sizeof(params), "\"buttonIndex\":%u,\"listIndex\":%d,\"wasAbove\":%d", c.index + 1u,
                         static_cast<int>(c.a), static_cast<int>(c.b));
            else if (c.type == NodeType::UpDownButton)
                snprintf(params, sizeof(params), "\"listIndex\":%d,\"currentValue\":%g", static_cast<int>(c.a), static_cast<double>(c.b));
            else
                snprintf(params, sizeof(params), "\"%s\":%s", c.type == NodeType::Switch ? "selectIn2" : "selectOut2",
                         c.a != 0.0f ? "true" : "false");
            char json[192];
            snprintf(json, sizeof(json), "{\"type\":\"deviceParamUpdate\",\"widgetId\":\"%.23s\",\"params\":{%s}}", c.widget, params);
            if (s_broadcast != nullptr) s_broadcast(json);
        }
        count = 0;
        sent_ms = now;
    };
    Change change;
    while (Synth::engine().takePanelChange(change)) {
        size_t i = 0;
        while (i < count && (changes[i].index != change.index || strcmp(changes[i].widget, change.widget) != 0)) ++i;
        if (i == std::size(changes)) {
            flush();
            i = 0;
        }
        if (i == count) ++count;
        changes[i] = change;
    }
    if (count != 0 && now - sent_ms >= kBrowserMs) flush();
}

inline void task(void *) {
    TickType_t wake = xTaskGetTickCount();
    while (true) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_configure.exchange(false)) configure();
        read_adc();
        const uint32_t now = now_ms();
        for (int i = 0; i < panel::kElements; ++i) {
            const Element &e = settings().elements[i];
            if (e.kind == Kind::None) continue;
            if (e.pot()) poll_pot(i, e, now);
            else poll_contacts(i, e, now);
            report(i, e, now);
        }
        xSemaphoreGive(s_lock);
        report_changes(now);
#if !defined(CONFIG_APP_ENABLE_LVGL)
        follow_preset();
#endif
        if (xTaskDelayUntil(&wake, pdMS_TO_TICKS(kTickMs)) == pdFALSE) {
            wake = xTaskGetTickCount(); // late: do not catch up
            vTaskDelay(1);
        }
    }
}

// ADS1115 with its own register set (not the DFRobot CV module): one conversion at a time per module, all modules at once.
inline void ads_task(void *) {
    static i2c_master_dev_handle_t devices[2][4] = {};
    static uint32_t retry_ms[2][4] = {};
    while (true) {
        struct { int8_t element[4]; } modules[2][4];
        memset(modules, -1, sizeof(modules));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < panel::kElements; ++i) {
            const Element &e = settings().elements[i];
            if (e.kind == Kind::Ads) modules[e.port][e.address - 0x48].element[e.channel] = static_cast<int8_t>(i);
        }
        xSemaphoreGive(s_lock);
        for (int channel = 0; channel < 4; ++channel) {
            bool started[2][4] = {}, waiting = false;
            const uint32_t now = now_ms();
            for (int port = 0; port < 2; ++port) {
                for (int m = 0; m < 4; ++m) {
                    const int element = modules[port][m].element[channel];
                    if (element < 0 || static_cast<int32_t>(now - retry_ms[port][m]) < 0) continue;
                    i2c_master_dev_handle_t &device = devices[port][m];
                    if (device == nullptr) {
                        i2c_master_bus_handle_t bus = Board::get_i2c_bus_handle(port);
                        i2c_device_config_t config = {};
                        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
                        config.device_address = static_cast<uint16_t>(0x48 + m);
                        config.scl_speed_hz = Board::i2c_bus_frequency_hz(port);
                        // Probed first: a transfer to a missing address fills the log.
                        if (bus == nullptr || i2c_master_probe(bus, config.device_address, 20) != ESP_OK ||
                            i2c_master_bus_add_device(bus, &config, &device) != ESP_OK) {
                            device = nullptr;
                            retry_ms[port][m] = now + 2000;
                            s_reading[element].store(-1.0f);
                            continue;
                        }
                    }
                    // Single conversion, input A<channel> against GND, +-4.096 V, 860 per second, comparator off.
                    const uint8_t start[3] = {0x01, static_cast<uint8_t>(0xC3 | channel << 4), 0xE3};
                    started[port][m] = i2c_master_transmit(device, start, sizeof(start), 20) == ESP_OK;
                    waiting |= started[port][m];
                    if (!started[port][m]) {
                        retry_ms[port][m] = now + 2000;
                        s_reading[element].store(-1.0f);
                    }
                }
            }
            if (waiting) vTaskDelay(std::max<TickType_t>(pdMS_TO_TICKS(3), 2));
            for (int port = 0; port < 2; ++port) {
                for (int m = 0; m < 4; ++m) {
                    if (!started[port][m]) continue;
                    const uint8_t reg = 0x00;
                    uint8_t data[2] = {};
                    const bool ok = i2c_master_transmit_receive(devices[port][m], &reg, 1, data, sizeof(data), 20) == ESP_OK;
                    const auto value = static_cast<int16_t>(data[0] << 8 | data[1]);
                    constexpr float kSupply = 3.3f / 4.096f * 32768.0f;
                    s_reading[modules[port][m].element[channel]].store(
                        ok ? std::clamp(static_cast<float>(value) / kSupply, 0.0f, 1.0f) : -1.0f);
                }
            }
        }
        vTaskDelay(1);
        bool any_left = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (const Element &e : settings().elements) any_left |= e.kind == Kind::Ads;
        if (!any_left) s_ads_task = nullptr;
        xSemaphoreGive(s_lock);
        if (!any_left) vTaskDelete(nullptr);
    }
}

// With the lock held: starts the tasks the setup needs. The panel task stays once it runs.
inline void start_tasks() {
    bool any = false, ads = false;
    for (const Element &e : settings().elements) {
        any |= e.kind != Kind::None;
        ads |= e.kind == Kind::Ads;
    }
    if (any && s_task == nullptr &&
        xTaskCreatePinnedToCore(task, "panel", kTaskStack, nullptr, 6, &s_task, 0) != pdPASS) ESP_LOGE(kTag, "no memory for the panel task");
    if (ads && Hardware::active().ads1115_pots && s_ads_task == nullptr &&
        xTaskCreatePinnedToCore(ads_task, "panel_ads", 3584, nullptr, 5, &s_ads_task, 0) != pdPASS)
        ESP_LOGE(kTag, "no memory for the ADS1115 task");
}
} // namespace detail

/** @brief Starts what the stored setup needs. After the engine and the I2C buses. */
inline void init() {
    detail::s_lock = xSemaphoreCreateMutex();
    for (auto &reading : detail::s_reading) reading.store(-1.0f);
    if (detail::s_lock == nullptr || !any()) return;
    detail::s_configure.store(true);
    detail::start_tasks();
}

/** @brief Checks a setup: every pin usable, free and used once. Writes a message for the user on failure. */
inline bool validate(const Settings &s, int led_pin, char *error, size_t size) {
    uint64_t used = 0;
    for (int i = 0; i < panel::kElements; ++i) {
        const Element &e = s.elements[i];
        if (e.kind == Kind::None) continue;
        const auto fail = [&](const char *text) {
            snprintf(error, size, "Panel %d: %s", i + 1, text);
            return false;
        };
        if ((e.kind == Kind::Encoder && (e.a < 0 || e.b < 0)) || (e.kind == Kind::Button && e.button < 0) ||
            (e.kind == Kind::Pot && e.a < 0)) return fail("select its pins");
        int unit, channel;
        if (e.kind == Kind::Pot && !analog_pin(e.a, unit, channel)) return fail("this pin cannot read a pot");
        if (e.kind == Kind::Ads) {
            for (int j = 0; j < i; ++j) {
                const Element &other = s.elements[j];
                if (other.kind == Kind::Ads && other.port == e.port && other.address == e.address && other.channel == e.channel)
                    return fail("this input of the ADS1115 is already used");
            }
        }
        for (const int pin : {e.a, e.b, e.button}) {
            if (pin < 0) continue;
            char text[80];
            const char *owner = Hardware::pin_owner(pin);
            if (owner == nullptr) owner = Hardware::other_pin_owner(pin, led_pin, false);
            if (owner == nullptr && used >> pin & 1) owner = "another element";
            if (!GPIO_IS_VALID_GPIO(pin)) snprintf(text, sizeof(text), "GPIO%d cannot be used", pin);
            else if (owner != nullptr) snprintf(text, sizeof(text), "GPIO%d is already used by %s", pin, owner);
            else {
                used |= 1ULL << pin;
                continue;
            }
            return fail(text);
        }
    }
    return true;
}

/** @brief Takes over a validated setup at once and saves it in the next output pause. */
inline void apply_settings(const Settings &s) {
    if (detail::s_lock == nullptr) { // safe start: only stored
        settings() = s;
        request_save();
        return;
    }
    uint64_t released = 0;
    xSemaphoreTake(detail::s_lock, portMAX_DELAY);
    for (const Element &e : settings().elements)
        for (const int pin : {e.a, e.b, e.button})
            if (pin >= 0) released |= 1ULL << pin;
    settings() = s;
    detail::s_configure.store(true);
    detail::start_tasks();
    xSemaphoreGive(detail::s_lock);
    for (int pin = 0; pin < SOC_GPIO_PIN_COUNT; ++pin)
        if (released >> pin & 1 && !uses_pin(pin)) gpio_reset_pin(static_cast<gpio_num_t>(pin));
    request_save();
}

/** @brief "Clear" in the Global MIDI Controls: no element has this function any more. */
inline void clear_global(int target) {
    if (detail::s_lock == nullptr || !any()) return;
    xSemaphoreTake(detail::s_lock, portMAX_DELAY);
    detail::bind_global(target, -1);
    xSemaphoreGive(detail::s_lock);
}

/** @brief Number (1..16) of the element with this function (Synth::GlobalMidiTarget), 0 = none. */
inline int global_element(int target) {
    for (int i = 0; i < panel::kElements; ++i) {
        const Element &e = settings().elements[i];
        if ((target == Synth::kMidiTempo && e.turns() && e.turn == Turn::Tempo) ||
            (target == Synth::kMidiVolume && e.turns() && e.turn == Turn::Volume) ||
            (target == Synth::kMidiPrevPreset && e.presses() && e.press == Press::PrevPreset) ||
            (target == Synth::kMidiNextPreset && e.presses() && e.press == Press::NextPreset)) return i + 1;
    }
    return 0;
}

/** @brief Reading of a pot (0..1 of the supply), -1 = none. For "Calibrate". */
inline float reading(int element) { return detail::s_reading[element].load(); }

} // namespace Feature::Panel
