#pragma once

#include <new>

#include "app_core.hpp"
#include "audio/engine/MasterClock.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "midi_settings.hpp"
#include "open_notes.hpp"

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
#include "features/usb/host/usb_midi_host.hpp"
#endif
#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
#include "features/ble/ble_midi_host.hpp"
#endif
#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_MIDI)
#include "features/usb/device/usb_device_midi.hpp"
#endif

/// Everything the device sends over MIDI goes through here: one task writes to all connections, messages of the
/// patch and the clock at the moment they are heard, all others at once.
namespace Feature::Midi {

enum Port : uint8_t { kUsbHost = 1 << 0, kBluetooth = 1 << 1, kComputer = 1 << 2 };
constexpr uint8_t kAllPorts = synth::kAllMidiPorts;

namespace detail {
enum Origin : uint8_t { kPatch, kPlayed, kThrough, kOriginCount, kOther = kOriginCount };

struct Message {
    int64_t due_us;
    Origin origin;
    uint8_t ports, status, data1, data2; // status 0: end everything of this origin, with data1 of all origins
};

// The time a rendered block waits in the DMA buffers before it is heard. Clock and notes of the patch wait as long.
constexpr int64_t kOutputDelayUs = static_cast<int64_t>(CONFIG_AUDIO_I2S_DMA_DESC_NUM) *
                                   CONFIG_AUDIO_I2S_DMA_FRAME_NUM * 1000000 / synth::kSampleRate;
constexpr int64_t kClockSourceTimeoutUs = 2000000;

inline QueueHandle_t s_timed = nullptr, s_immediate = nullptr;
inline TaskHandle_t s_task = nullptr;
inline esp_timer_handle_t s_timer = nullptr;
inline OpenNotes *s_open = nullptr; // one per origin; belongs to the task
inline std::atomic<bool> s_timed_lost{false};
inline std::atomic<uint8_t> s_clock_port{0};
inline std::atomic<int64_t> s_clock_us{0};

inline void deliver(uint8_t ports, uint8_t status, uint8_t data1, uint8_t data2) {
    const uint8_t bytes[3] = {status, data1, data2};
    const uint8_t type = status & 0xF0;
    const size_t length = status >= 0xF8 ? 1 : type == 0xC0 || type == 0xD0 ? 2 : 3;
#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_MIDI)
    if ((ports & kComputer) != 0 && computer_port_active()) Feature::USBDevice::MIDI::send(bytes, length);
#endif
#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
    if ((ports & kUsbHost) != 0 && Feature::MIDI::is_connected()) Feature::MIDI::send(bytes, length);
#endif
#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
    if ((ports & kBluetooth) != 0)
        for (const auto &conn : Feature::BLE::midi_connections)
            if (conn.conn_handle != 0xffff && conn.chr_handle != 0)
                Feature::BLE::MIDI::send(conn.conn_handle, bytes, length);
#endif
}

inline void handle(const Message &m) {
    if (m.status == 0) {
        for (int origin = 0; origin < kOriginCount; ++origin)
            if (origin == m.origin || m.data1 != 0) s_open[origin].release(deliver);
    } else deliver(m.origin < kOriginCount ? s_open[m.origin].track(m.ports, m.status, m.data1, m.data2) : m.ports,
                 m.status, m.data1, m.data2);
}

inline void task(void *) {
    Message m;
    while (true) {
        while (xQueueReceive(s_immediate, &m, 0) == pdTRUE) handle(m);
        if (s_timed_lost.exchange(false)) s_open[kPatch].release(deliver); // maybe a note-off was among them
        if (xQueuePeek(s_timed, &m, 0) == pdTRUE) {
            const int64_t wait = m.due_us - esp_timer_get_time();
            if (wait <= 50) {
                xQueueReceive(s_timed, &m, 0);
                handle(m);
                continue;
            }
            esp_timer_stop(s_timer);
            esp_timer_start_once(s_timer, static_cast<uint64_t>(wait));
        }
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

inline void post(Origin origin, uint8_t ports, uint8_t status, uint8_t data1, uint8_t data2) {
    const Message m{0, origin, ports, status, data1, data2};
    if (s_task == nullptr) return;
    // Outside the render task a short wait is fine, and a lost note-off is not.
    xQueueSend(s_immediate, &m, status == 0 || (status & 0xF0) == 0x80 ? pdMS_TO_TICKS(20) : 0);
    xTaskNotifyGive(s_task);
}

// synth::MidiSend, on the render task.
inline void send_from_patch(uint8_t ports, uint8_t status, uint8_t data1, uint8_t data2, int64_t at_us) {
    if (status >= 0xF8 && !enabled(kSendClock)) return;
    const Message m{at_us + kOutputDelayUs, kPatch, ports, status, data1, data2};
    if (xQueueSend(s_timed, &m, 0) != pdTRUE) s_timed_lost.store(true, std::memory_order_relaxed);
    xTaskNotifyGive(s_task);
}
} // namespace detail

/** @brief Notes, bend and modulation played on the display or in the browser. */
inline void played(uint8_t status, uint8_t data1, uint8_t data2) {
    if (enabled(kSendPlayed)) detail::post(detail::kPlayed, kAllPorts, status, data1, data2);
}

/** @brief Value of a learned control for the controllers. False: not connected, try again later. */
inline bool feedback(uint8_t status, uint8_t data1, uint8_t data2) {
    if (enabled(kCcFeedback)) {
        const detail::Message m{0, detail::kOther, kAllPorts, status, data1, data2};
        if (detail::s_task == nullptr || xQueueSend(detail::s_immediate, &m, 0) != pdTRUE) return false;
        xTaskNotifyGive(detail::s_task);
    }
    return true;
}

/**
 * @brief A message that came in on `port`: passes it on to the other connections if asked to.
 * @return true if it is for the synth, false for clock and everything the synth does not know.
 */
template <typename PostClock>
bool received(Port port, uint8_t status, uint8_t data1, uint8_t data2, int64_t us, PostClock post_clock) {
    using namespace detail;
    const auto others = static_cast<uint8_t>(kAllPorts & ~port);
    if (status >= 0x80 && status < 0xF0) {
        if (enabled(kThru)) post(kThrough, others, status, data1, data2);
        return true;
    }
    if (status != 0xF8 && status != 0xFA && status != 0xFB && status != 0xFC) return false;
    if (!enabled(kExternalClock)) return false;
    // The first sender leads. Another one takes over when it has been silent for a while.
    if (s_clock_port.load() != port && us - s_clock_us.load() < kClockSourceTimeoutUs && s_clock_port.load() != 0)
        return false;
    s_clock_port.store(port);
    s_clock_us.store(us);
    post_clock(status, us);
    if (enabled(kSendClock)) post(kOther, others, status, 0, 0);
    return false;
}

/** @brief Changes the switches in `mask` and ends the notes of everything that is switched off by it. */
inline void change(uint8_t mask, uint8_t values) {
    const uint8_t before = flags();
    set_flags(mask, values);
    const auto off = static_cast<uint8_t>(before & ~flags());
    synth::gExternalClock.store(enabled(kExternalClock));
    if ((off & kSendPlayed) != 0) detail::post(detail::kPlayed, 0, 0, 0, 0);
    if ((off & kThru) != 0) detail::post(detail::kThrough, 0, 0, 0, 0);
    if ((off & kSendClock) != 0 && synth::transport().running()) detail::post(detail::kOther, kAllPorts, 0xFC, 0, 0);
}

inline esp_err_t init() {
    using namespace detail;
    synth::gExternalClock.store(enabled(kExternalClock));
    void *memory = heap_caps_malloc(sizeof(OpenNotes) * kOriginCount, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) return ESP_ERR_NO_MEM;
    s_open = static_cast<OpenNotes *>(memory);
    for (int i = 0; i < kOriginCount; ++i) new (&s_open[i]) OpenNotes();
    s_timed = xQueueCreate(96, sizeof(Message));
    s_immediate = xQueueCreate(64, sizeof(Message));
    const esp_timer_create_args_t timer = {
        .callback = [](void *) { xTaskNotifyGive(s_task); },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "midi_out",
        .skip_unhandled_events = true,
    };
    if (s_timed == nullptr || s_immediate == nullptr || esp_timer_create(&timer, &s_timer) != ESP_OK) return ESP_ERR_NO_MEM;
    // Above everything but the drivers, for an even clock. It sleeps nearly all the time.
    if (xTaskCreatePinnedToCore(task, "midi_out", 3072, nullptr, 18, &s_task, App::MAIN_CORE) != pdPASS)
        return ESP_ERR_NO_MEM;
    synth::gMidiSend = &send_from_patch;
    return ESP_OK;
}

} // namespace Feature::Midi
