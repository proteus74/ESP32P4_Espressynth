#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "app_core.hpp"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "midi_stream.hpp"

/// MIDI over the classic sockets (DIN or TRS): a UART at 31250 baud. The pins are add-on hardware, set in the web UI
/// (features/io/hardware_settings.hpp, "uartMidi"). The pins carry 3.3 V: MIDI IN goes through an optocoupler,
/// MIDI OUT through 33 ohms (pin 5) with 10 ohms from 3.3 V to pin 4.
namespace Feature::Midi::Uart {

struct Event {
    uint8_t status, data1, data2;
};
using EventCallback = void (*)(const Event &event);

namespace detail {
constexpr const char *kTag = "UartMidi";
constexpr uart_port_t kPort = UART_NUM_1; // nothing else uses it; the console is USB
constexpr int kTxBuffer = 2048;           // about 170 messages, a sixth of a second of a full line
inline std::atomic<bool> s_sending{false};
inline EventCallback s_callback = nullptr;

inline void task(void *) {
    StreamParser parser;
    uint8_t bytes[32];
    while (true) {
        // One byte with a wait, then whatever else is there: a message is passed on as soon as it is complete.
        int count = uart_read_bytes(kPort, bytes, 1, portMAX_DELAY);
        if (count <= 0) continue;
        size_t waiting = 0;
        uart_get_buffered_data_len(kPort, &waiting);
        if (waiting > 0) {
            const int more = uart_read_bytes(kPort, bytes + 1, std::min(waiting, sizeof(bytes) - 1), 0);
            if (more > 0) count += more;
        }
        for (int i = 0; i < count; ++i) {
            parser.feed(bytes[i], [](uint8_t status, uint8_t data1, uint8_t data2) {
                if (s_callback != nullptr) s_callback({status, data1, data2});
            });
        }
    }
}
} // namespace detail

/** @brief Called on the UART MIDI task for every message that came in. Set before init(). */
inline void set_callback(EventCallback callback) { detail::s_callback = callback; }

/** @brief True if messages can be sent (MIDI OUT has a pin and the driver runs). */
inline bool is_sending() { return detail::s_sending.load(std::memory_order_relaxed); }

/**
 * @brief Sends one message. Never waits: when the line is behind by more than the buffer, the message is dropped.
 */
inline esp_err_t send(const uint8_t *bytes, size_t length) {
    if (!is_sending()) return ESP_ERR_INVALID_STATE;
    size_t free_space = 0;
    if (uart_get_tx_buffer_free_size(detail::kPort, &free_space) != ESP_OK || free_space < length) return ESP_ERR_NO_MEM;
    return uart_write_bytes(detail::kPort, bytes, length) == static_cast<int>(length) ? ESP_OK : ESP_FAIL;
}

/**
 * @brief Starts MIDI on the UART.
 * @param rx_pin MIDI IN, -1 = none.
 * @param tx_pin MIDI OUT, -1 = none.
 */
inline esp_err_t init(int rx_pin, int tx_pin) {
    using namespace detail;
    if (rx_pin < 0 && tx_pin < 0) return ESP_ERR_INVALID_ARG;
    uart_config_t config{};
    config.baud_rate = 31250;
    config.data_bits = UART_DATA_8_BITS;
    config.parity = UART_PARITY_DISABLE;
    config.stop_bits = UART_STOP_BITS_1;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    esp_err_t err = uart_driver_install(kPort, 256, tx_pin >= 0 ? kTxBuffer : 0, 0, nullptr, 0);
    if (err != ESP_OK) return err;
    err = uart_param_config(kPort, &config);
    if (err == ESP_OK) {
        err = uart_set_pin(kPort, tx_pin >= 0 ? tx_pin : UART_PIN_NO_CHANGE, rx_pin >= 0 ? rx_pin : UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK && rx_pin >= 0) {
        // Every byte at once instead of after 120 bytes or a pause: a note must not wait for the next one.
        uart_set_rx_full_threshold(kPort, 1);
        // The optocoupler only pulls down; without it nothing may come in either.
        gpio_set_pull_mode(static_cast<gpio_num_t>(rx_pin), GPIO_PULLUP_ONLY);
        // Sound data, so on the audio core like the USB MIDI task. 3072: the same path down to the synth as there.
        if (xTaskCreatePinnedToCore(task, "uart_midi", 3072, nullptr, 5, nullptr, App::AUDIO_CORE) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err != ESP_OK) {
        uart_driver_delete(kPort);
        return err;
    }
    s_sending.store(tx_pin >= 0);
    ESP_LOGI(kTag, "MIDI sockets: IN GPIO%d, OUT GPIO%d", rx_pin, tx_pin);
    return ESP_OK;
}

} // namespace Feature::Midi::Uart
