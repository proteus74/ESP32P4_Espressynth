#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include "app_core.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/usbh.h"
#include "class/midi/midi_host.h"
#include "host/usbh_pvt.h"
#include <atomic>

// Several devices at once (behind a hub): every one plays the synth, and all that take MIDI get what is sent.
namespace Feature::MIDI {

constexpr int kMaxDevices = CFG_TUH_MIDI;

struct Event {
    uint8_t status;     // 0: the device is gone or messages of it were lost - what it holds has to end
    uint8_t data1;
    uint8_t data2;
    uint8_t channel;    // 0-15, decoded from status & 0x0f
    uint8_t device;     // index of the device, 0..kMaxDevices-1
};

using EventCallback = void (*)(const Event& event);

namespace {
constexpr const char* TAG = "USBMIDI";
struct midi_packet_t { uint8_t data[4]; }; // data[0]: index of the device; data[1] == 0: that device is gone
inline QueueHandle_t queue = nullptr;
inline Feature::MIDI::EventCallback event_callback = nullptr;
inline uint8_t device_addresses[kMaxDevices] = {}; // USB address per index, 0 = none
inline std::atomic<uint8_t> mounted{0};  // one bit per index
inline std::atomic<uint8_t> tx_ready{0}; // the mounted devices that take MIDI
inline bool connected = false;           // any device mounted; belongs to the USB host task
inline std::atomic<uint32_t> connection_generation{0};
inline std::atomic<uint32_t> rx_dropped{0}; // packets lost because midi_task fell behind
inline std::atomic<uint8_t> rx_lost{0};     // devices whose packets or whose unplugging did not fit into the queue

// Outgoing messages: TinyUSB host is not thread-safe, so send() (called from httpd, the synth
// engine, ...) only queues; tx_drain() runs inside the USB host task via usbh_defer_func().
// Calling tuh_midi_stream_write() directly from other tasks raced the host stack and HCD ISR
// and wedged the whole USB host after a few web-UI knob turns.
// One entry per device and message: the upper half of `cable` is the index of the device, the lower the cable.
// tools/audio_engine_parity/control-memory-native.test.mjs runs tx_drain() and tuh_midi_tx_cb() on a computer.
struct tx_message_t { uint8_t cable; uint8_t length; uint8_t data[3]; };
inline QueueHandle_t tx_queue = nullptr;
inline std::atomic<bool> tx_drain_pending{false};
inline uint8_t tx_offset = 0; // USB-host task owns partial stream writes.
constexpr int64_t kTxStallUs = 500000;
inline std::atomic<int64_t> tx_full_since{0};
inline std::atomic<uint8_t> tx_stalled{0}; // devices that took nothing for kTxStallUs: left out until plugged in again

inline void tx_drain(void*) {
    tx_drain_pending = false;
    if (tx_queue == nullptr) return;
    if (!connected) {
        xQueueReset(tx_queue);
        tx_offset = 0;
        return;
    }
    tx_message_t message{};
    uint8_t flush = 0; // the devices that were written to
    while (xQueuePeek(tx_queue, &message, 0) == pdTRUE) {
        const uint8_t idx = message.cable >> 4;
        if (tuh_midi_mounted(idx)) {
            flush |= static_cast<uint8_t>(1u << idx);
            tx_offset += tuh_midi_stream_write(idx, message.cable & 0x0f, message.data + tx_offset,
                                              message.length - tx_offset);
            if (tx_offset < message.length) break; // Retry when the endpoint has space.
        } // else unplugged in the meantime: its messages are dropped
        xQueueReceive(tx_queue, &message, 0);
        tx_offset = 0;
    }
    for (uint8_t idx = 0; flush != 0; ++idx, flush >>= 1) {
        if ((flush & 1) != 0) tuh_midi_write_flush(idx);
    }
}

// On the USB host task. The queue is in order, so a device that takes nothing would hold up all others for good:
// it is left out, and what waits is dropped - it is half a second old by now.
inline void tx_unblock(void*) {
    tx_message_t head{};
    if (tx_queue == nullptr || xQueuePeek(tx_queue, &head, 0) != pdTRUE) return;
    tx_stalled.fetch_or(static_cast<uint8_t>(1u << (head.cable >> 4)));
    xQueueReset(tx_queue);
    tx_offset = 0;
    ESP_LOGW(TAG, "MIDI device %u takes no data: nothing is sent to it until it is plugged in again", head.cable >> 4);
}

inline void midi_task(void*) {
    midi_packet_t packet{};
    while (xQueueReceive(queue, &packet, portMAX_DELAY) == pdTRUE) {
        if (event_callback != nullptr) {
            event_callback({packet.data[1], packet.data[2], packet.data[3],
                            static_cast<uint8_t>(packet.data[1] & 0x0f), packet.data[0]});
        }
        // A note-off may be among what was lost. Once all that did arrive is through, the notes of those devices end.
        if (rx_lost.load(std::memory_order_relaxed) != 0 && uxQueueMessagesWaiting(queue) == 0) {
            uint8_t lost = rx_lost.exchange(0);
            for (uint8_t idx = 0; lost != 0 && event_callback != nullptr; ++idx, lost >>= 1) {
                if ((lost & 1) != 0) event_callback({0, 0, 0, 0, idx});
            }
        }
    }
}
} // namespace

/**
 * @brief Register a callback invoked from the MIDI task for every received message.
 *        Pass nullptr to unregister. Only one callback is stored at a time.
 */
inline void set_callback(EventCallback callback) {
    event_callback = callback;
}

/**
 * @brief True if at least one USB MIDI device is currently mounted.
 */
inline bool is_connected() {
    return mounted.load(std::memory_order_acquire) != 0;
}

/**
 * @brief USB device address (tuh_midi_mount_cb_t::daddr) of the device at `index`, 0..kMaxDevices-1; 0 if there
 *        is none. Lets a status display (e.g. GET /api/midi/devices) list the devices.
 */
inline uint8_t device_address(int index) {
    return index >= 0 && index < kMaxDevices && (mounted.load(std::memory_order_acquire) >> index & 1u) != 0
               ? device_addresses[index] : 0;
}

/** @brief Number of mounted USB MIDI devices. */
inline int device_count() {
    return __builtin_popcount(mounted.load(std::memory_order_acquire));
}

/** @brief Address of the first mounted device, 0 if there is none. */
inline uint8_t connected_device_address() {
    for (int index = 0; index < kMaxDevices; ++index) {
        if (device_address(index) != 0) return device_address(index);
    }
    return 0;
}
inline uint32_t connection_sequence() { return connection_generation.load(std::memory_order_acquire); }
/** @brief Incoming packets dropped since boot because the relay queue was full. */
inline uint32_t rx_drop_count() { return rx_dropped.load(std::memory_order_relaxed); }

/**
 * @brief Send one MIDI message (e.g. {0x90, 0x3C, 0x7F} for Note On) to every connected
 *        device that takes MIDI, on the given virtual cable. Returns ESP_ERR_INVALID_STATE
 *        if there is none, ESP_ERR_NO_MEM if it did not fit for all of them.
 */
inline esp_err_t send(const uint8_t* bytes, size_t length, uint8_t cable = 0) {
    if (bytes == nullptr || length == 0) return ESP_ERR_INVALID_ARG;
    if (length > sizeof(tx_message_t::data)) return ESP_ERR_INVALID_SIZE;
    const auto targets = static_cast<uint8_t>(tx_ready.load(std::memory_order_acquire) &
                                              ~tx_stalled.load(std::memory_order_relaxed));
    if (targets == 0 || tx_queue == nullptr) return ESP_ERR_INVALID_STATE;
    tx_message_t message{};
    message.length = static_cast<uint8_t>(length);
    std::memcpy(message.data, bytes, length);
    bool full = false;
    for (uint8_t idx = 0; idx < kMaxDevices; ++idx) {
        if ((targets >> idx & 1u) == 0) continue;
        message.cable = static_cast<uint8_t>(idx << 4 | (cable & 0x0f));
        full |= xQueueSend(tx_queue, &message, 0) != pdTRUE;
    }
    // Full on every try for kTxStallUs: the device at the head of the queue takes nothing.
    const int64_t now = esp_timer_get_time();
    int64_t since = 0;
    if (!full) {
        tx_full_since.store(0, std::memory_order_relaxed);
    } else if (!tx_full_since.compare_exchange_strong(since, now) && now - since > kTxStallUs) {
        tx_full_since.store(0, std::memory_order_relaxed);
        usbh_defer_func(tx_unblock, nullptr, false);
    }
    // At most one drain request in the USB host event queue at a time, so a fast-turning
    // knob can't flood it.
    if (!tx_drain_pending.exchange(true)) {
        usbh_defer_func(tx_drain, nullptr, false);
    }
    return full ? ESP_ERR_NO_MEM : ESP_OK;
}

} // namespace Feature::MIDI

extern "C" __attribute__((used)) void usb_midi_host_start() {
    using namespace Feature::MIDI;
    // 256 x 4 B: absorbs a fast multi-knob sweep while the render task holds core 1.
    queue = xQueueCreate(256, sizeof(midi_packet_t));
    // 64 messages for each of the devices that can be connected at once.
    tx_queue = xQueueCreate(64 * kMaxDevices, sizeof(tx_message_t));
    // MIDI is sound data, so this relay task runs on the audio core (see app_core.hpp),
    // separate from the mixed USB Host task (HID + raw MIDI byte parsing) that feeds it.
    // 2048: measured peak usage (CLI "top") is ~1170B - each loop iteration just decodes one
    // fixed-size 4-byte USB-MIDI packet and forwards it via the event callback (dispatch_midi
    // -> onMidiEvent -> a bounded xQueueSend), no recursion/unbounded depth - leaves ~1.7x
    // headroom over the observed worst case rather than the original 3072's ~2.6x.
    xTaskCreatePinnedToCore(midi_task, "usb_midi_task", 2048, nullptr, 5, nullptr, App::AUDIO_CORE);
    ESP_LOGI(TAG, "TinyUSB MIDI host enabled");
}

extern "C" __attribute__((used)) void tuh_midi_mount_cb(uint8_t idx, const tuh_midi_mount_cb_t* data) {
    using namespace Feature::MIDI;
    ESP_LOGI(TAG, "MIDI mounted: address=%u index=%u in=%u out=%u", data->daddr, idx, data->rx_cable_count,
             data->tx_cable_count);
    if (idx >= kMaxDevices) return;
    const auto bit = static_cast<uint8_t>(1u << idx);
    device_addresses[idx] = data->daddr;
    tx_stalled.fetch_and(static_cast<uint8_t>(~bit));
    // A keyboard without a MIDI input must not get messages: they would never leave the queue.
    if (data->tx_cable_count > 0) tx_ready.fetch_or(bit);
    mounted.fetch_or(bit, std::memory_order_release);
    connected = true;
    connection_generation.fetch_add(1, std::memory_order_release);
}

extern "C" __attribute__((used)) void tuh_midi_umount_cb(uint8_t idx) {
    using namespace Feature::MIDI;
    ESP_LOGI(TAG, "MIDI removed: index=%u", idx);
    if (idx >= kMaxDevices) return;
    const auto bit = static_cast<uint8_t>(1u << idx);
    tx_ready.fetch_and(static_cast<uint8_t>(~bit));
    connected = mounted.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_release) != bit;
    // Behind what the device sent last, so that the relay task ends what it still holds after that.
    const midi_packet_t gone{{idx, 0, 0, 0}};
    if (queue == nullptr || xQueueSend(queue, &gone, 0) != pdTRUE) rx_lost.fetch_or(bit);
    // Drops what still waits for this device.
    if (tx_queue != nullptr && !tx_drain_pending.exchange(true)) usbh_defer_func(tx_drain, nullptr, false);
}

extern "C" __attribute__((used)) void tuh_midi_rx_cb(uint8_t idx, uint32_t bytes) {
    using namespace Feature::MIDI;
    uint8_t packet[4];
    while (bytes >= 4 && tuh_midi_packet_read(idx, packet)) {
        // CIN 0x0/0x1 (Reserved/Miscellaneous) packets are how many devices pad a bulk
        // transfer to a full multiple of 4 bytes - not real MIDI messages. Forwarding them
        // used to flood the engine + web log with bogus "status=0x00" events on every
        // keypress and overwhelm httpd's async send queue. Drop them here, same filter
        // UsbMidiEvent::parse() already applies to the USB-device side.
        const uint8_t cin = packet[0] & 0x0f;
        // Clock, start, continue and stop skip the relay task, because their arrival time counts.
        // The callback only posts to a queue. Active sensing and reset are of no use here.
        if (packet[1] >= 0xF8) {
            if (packet[1] <= 0xFC && event_callback != nullptr) event_callback({packet[1], 0, 0, 0, idx});
            bytes -= 4;
            continue;
        }
        // Only packets that start a message: the rest of a system exclusive message is data nobody here reads.
        if (cin != 0x0 && cin != 0x1 && packet[1] >= 0x80 && queue != nullptr && idx < kMaxDevices) {
            const midi_packet_t event{{idx, packet[1], packet[2], packet[3]}};
            if (xQueueSend(queue, &event, 0) != pdTRUE) {
                rx_dropped.fetch_add(1, std::memory_order_relaxed);
                rx_lost.fetch_or(static_cast<uint8_t>(1u << idx), std::memory_order_relaxed);
            }
        }
        bytes -= 4;
    }
}

extern "C" __attribute__((used)) void tuh_midi_tx_cb(uint8_t idx, uint32_t bytes) {
    using namespace Feature::MIDI;
    (void)idx;
    (void)bytes;
    if (tx_queue != nullptr && uxQueueMessagesWaiting(tx_queue) != 0 && !tx_drain_pending.exchange(true))
        usbh_defer_func(tx_drain, nullptr, false);
}
